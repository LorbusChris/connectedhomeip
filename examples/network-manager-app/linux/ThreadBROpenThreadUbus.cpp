/*
 *    Copyright (c) 2025 Project CHIP Authors
 *    All rights reserved.
 *
 *    Licensed under the Apache License, Version 2.0 (the "License");
 *    you may not use this file except in compliance with the License.
 *    You may obtain a copy of the License at
 *
 *        http://www.apache.org/licenses/LICENSE-2.0
 *
 *    Unless required by applicable law or agreed to in writing, software
 *    distributed under the License is distributed on an "AS IS" BASIS,
 *    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *    See the License for the specific language governing permissions and
 *    limitations under the License.
 */

#include "ThreadBROpenThreadUbus.h"

#include "UboxUtils.h"

#include <lib/support/CodeUtils.h>
#include <lib/support/Span.h>
#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>

#include <libubus.h>

#include <cstring>
#include <memory>
#include <unistd.h>
#include <utility>

using namespace chip::ubus;

namespace chip {

namespace {

// otError values in otbr's replies (openthread/error.h).
constexpr uint16_t kOtErrorNone         = 0;
constexpr uint16_t kOtErrorBusy         = 5;
constexpr uint16_t kOtErrorParse        = 6;
constexpr uint16_t kOtErrorInvalidArgs  = 7;
constexpr uint16_t kOtErrorInvalidState = 13;
constexpr uint16_t kOtErrorAlready      = 24;
constexpr uint16_t kOtErrorRejected     = 37;

constexpr auto kDeprovisionRetryDelay = System::Clock::Seconds16(1);

using ErrorField = BlobMsgField<uint16_t, CHIP_CTST("Error")>;

// INVALID_ARGUMENT, INCORRECT_STATE and BUSY tell the cluster that nothing changed.
CHIP_ERROR DriverError(int status, uint16_t otError)
{
    VerifyOrReturnError(status == UBUS_STATUS_OK, CHIP_ERROR_INTERNAL);
    switch (otError)
    {
    case kOtErrorNone:
        return CHIP_NO_ERROR;
    case kOtErrorParse:
    case kOtErrorInvalidArgs:
    case kOtErrorRejected: // by the Leader
        return CHIP_ERROR_INVALID_ARGUMENT;
    case kOtErrorInvalidState:
    case kOtErrorAlready:
        return CHIP_ERROR_INCORRECT_STATE;
    case kOtErrorBusy:
        return CHIP_ERROR_BUSY;
    default:
        return CHIP_ERROR_INTERNAL;
    }
}

// Takes a dataset as otbr reports it, where an empty one means none. False if it is invalid.
bool TakeDataset(Thread::OperationalDataset & target, ByteSpan tlvs)
{
    Thread::OperationalDatasetView dataset;
    if (tlvs.empty())
    {
        target.Clear();
        return true;
    }
    if (dataset.Init(tlvs) != CHIP_NO_ERROR)
    {
        ChipLogError(AppServer, "Ignoring an invalid dataset from otbr");
        return false;
    }
    target = dataset;
    return true;
}

// Holds the completion of an operation in flight; cancelling it clears the slot.
void Register(Callback::Cancelable *& slot, Callback::Cancelable * cancelable)
{
    slot                  = cancelable;
    cancelable->mContextA = &slot;
    cancelable->mCancel   = [](Callback::Cancelable * c) { *static_cast<Callback::Cancelable **>(c->mContextA) = nullptr; };
}

void Complete(Callback::Cancelable *& slot, CHIP_ERROR error)
{
    Callback::Cancelable * cancelable = std::exchange(slot, nullptr);
    VerifyOrReturn(cancelable != nullptr);
    cancelable->mCancel = nullptr;
    cancelable->Invalidate();
    DeviceLayer::ThreadBorderRouterDriver::CompletionCallback::FromCancelable(cancelable)->Invoke(error);
}

} // namespace

struct OpenThreadUbusBorderRouterDriver::Request
{
    ubus_request req                          = {};
    OpenThreadUbusBorderRouterDriver * driver = nullptr;
    Request ** slot                           = nullptr;
    RequestDone done                          = nullptr;
    ReplyHandler reply                        = nullptr;
    uint16_t otError                          = kOtErrorNone;
};

void OpenThreadUbusBorderRouterDriver::Init()
{
    mOtbr.SetResolvedCallback(
        [](UbusWatch & watch, void * self) { static_cast<OpenThreadUbusBorderRouterDriver *>(self)->OnOtbrResolved(); });
    mOtbr.SetLostCallback(
        [](UbusWatch & watch, void * self) { static_cast<OpenThreadUbusBorderRouterDriver *>(self)->OnOtbrLost(); });
    mOtbr.SetNotificationCallback([](UbusWatch & watch, void * self, ubus_request_data * req, const char * notification,
                                     blob_attr * msg) { static_cast<OpenThreadUbusBorderRouterDriver *>(self)->OnData(msg); });
    mUbusManager.Register(mOtbr);
}

void OpenThreadUbusBorderRouterDriver::OnStartup(Listener & listener)
{
    mListener = &listener;
    PushBorderRouterName();
    if (mBorderAgentIdValid)
    {
        mListener->OnBorderAgentIdChanged(BorderAgentId(mBorderAgentId));
    }
    mListener->OnInterfaceEnabledChanged(mInterfaceEnabled);
}

void OpenThreadUbusBorderRouterDriver::OnShutdown(Listener & listener)
{
    mListener = nullptr;
}

CHIP_ERROR OpenThreadUbusBorderRouterDriver::GetDataset(Thread::OperationalDataset & dataset, DatasetType type)
{
    if (!mDatasetsKnown)
    {
        // OnData() reports the datasets once otbr has stated them.
        RequestStatus();
        return CHIP_ERROR_NOT_CONNECTED;
    }
    const Thread::OperationalDataset & source = (type == DatasetType::kPending) ? mPendingDataset : mActiveDataset;
    VerifyOrReturnError(!source.IsEmpty(), CHIP_ERROR_NOT_FOUND);
    dataset = source;
    return CHIP_NO_ERROR;
}

CHIP_ERROR OpenThreadUbusBorderRouterDriver::SetActiveDataset(Thread::OperationalDatasetView dataset,
                                                              CompletionCallback::Owned onComplete)
{
    // BUSY and INCORRECT_STATE: nothing has reached otbr, so the cluster has nothing to revert.
    VerifyOrReturnError(mDatasetsKnown, CHIP_ERROR_BUSY);
    VerifyOrReturnError(mActiveDataset.IsEmpty(), CHIP_ERROR_INCORRECT_STATE);
    VerifyOrReturnError(mProvision == nullptr && mDeprovision == nullptr && !mDeprovisionWanted, CHIP_ERROR_BUSY);
    CHIP_ERROR err = Invoke("provision", dataset.AsByteSpan(), mProvision, &OpenThreadUbusBorderRouterDriver::OnProvisionDone);
    VerifyOrReturnError(err == CHIP_NO_ERROR, CHIP_ERROR_BUSY);
    mProvisioningDataset = dataset;
    Register(mActivation, onComplete.Take());
    return CHIP_NO_ERROR;
}

void OpenThreadUbusBorderRouterDriver::OnProvisionDone(int status, uint16_t otError)
{
    CHIP_ERROR err = DriverError(status, otError);
    if (err == CHIP_NO_ERROR)
    {
        // otbr answers once the dataset is committed and the join is under way, not
        // once attached: an attach can overrun the controller's interaction timeout.
        // The active_dataset_changed notification may still be on its way.
        mActiveDataset = mProvisioningDataset;
        SetInterfaceEnabled(true);
        if (mListener != nullptr)
        {
            mListener->OnDatasetChanged(DatasetType::kActive);
        }
    }
    else
    {
        ChipLogError(AppServer, "otbr provision failed: %s, otError %u", ubus_strerror(status), otError);
    }
    mProvisioningDataset.Clear();

    SubmitDeprovision(); // one that had to wait for this provision
    Complete(mActivation, err);
}

CHIP_ERROR OpenThreadUbusBorderRouterDriver::ClearActiveDataset(CompletionCallback::Owned onComplete)
{
    VerifyOrReturnError(mClear == nullptr, CHIP_ERROR_BUSY);
    Register(mClear, onComplete.Take());
    // A deprovision in flight already does the job. Otherwise one is sent as soon as
    // otbr is there and has answered a provision in flight, which it would race.
    mDeprovisionWanted = (mDeprovision == nullptr);
    SubmitDeprovision();
    return CHIP_NO_ERROR;
}

CHIP_ERROR OpenThreadUbusBorderRouterDriver::SetPendingDataset(Thread::OperationalDatasetView dataset,
                                                               CompletionCallback::Owned onComplete)
{
    VerifyOrReturnError(mDatasetsKnown, CHIP_ERROR_BUSY);
    CHIP_ERROR err = Invoke("set_pending", dataset.AsByteSpan(), mSetPending, &OpenThreadUbusBorderRouterDriver::OnSetPendingDone);
    VerifyOrReturnError(err == CHIP_NO_ERROR, CHIP_ERROR_BUSY);
    Register(mPendingUpdate, onComplete.Take());
    return CHIP_NO_ERROR;
}

void OpenThreadUbusBorderRouterDriver::OnSetPendingDone(int status, uint16_t otError)
{
    // otbr answers once the Leader has accepted or rejected the dataset. The
    // pending dataset itself arrives with the pending_dataset_changed notification.
    CHIP_ERROR err = DriverError(status, otError);
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(AppServer, "otbr set_pending failed: %s, otError %u", ubus_strerror(status), otError);
    }
    Complete(mPendingUpdate, err);
}

void OpenThreadUbusBorderRouterDriver::SubmitDeprovision()
{
    VerifyOrReturn(mDeprovisionWanted && mProvision == nullptr && mDeprovision == nullptr && mOtbr.Resolved());
    if (Invoke("deprovision", ByteSpan(), mDeprovision, &OpenThreadUbusBorderRouterDriver::OnDeprovisionDone) == CHIP_NO_ERROR)
    {
        mDeprovisionWanted = false;
        return;
    }
    LogErrorOnFailure(DeviceLayer::SystemLayer().StartTimer(kDeprovisionRetryDelay, RetryDeprovision, this));
}

void OpenThreadUbusBorderRouterDriver::RetryDeprovision(System::Layer * layer, void * self)
{
    static_cast<OpenThreadUbusBorderRouterDriver *>(self)->SubmitDeprovision();
}

void OpenThreadUbusBorderRouterDriver::OnDeprovisionDone(int status, uint16_t otError)
{
    if (status == UBUS_STATUS_CONNECTION_FAILED)
    {
        // otbr went away: send it again once otbr is back.
        mDeprovisionWanted = true;
        return;
    }
    if (status == UBUS_STATUS_OK && otError == kOtErrorBusy)
    {
        // otbr is stopping Thread, which is no reason to give up.
        mDeprovisionWanted = true;
        LogErrorOnFailure(DeviceLayer::SystemLayer().StartTimer(kDeprovisionRetryDelay, RetryDeprovision, this));
        return;
    }

    CHIP_ERROR err = CHIP_NO_ERROR;
    if (status == UBUS_STATUS_OK && otError == kOtErrorNone)
    {
        mActiveDataset.Clear();
        mPendingDataset.Clear();
        SetInterfaceEnabled(false);
        if (mListener != nullptr)
        {
            mListener->OnDatasetChanged(DatasetType::kActive);
            mListener->OnDatasetChanged(DatasetType::kPending);
        }
    }
    else
    {
        ChipLogError(AppServer, "otbr deprovision failed: %s, otError %u", ubus_strerror(status), otError);
        err = CHIP_ERROR_INTERNAL;
        RequestStatus(); // otbr kept state that the cache may no longer show
    }
    Complete(mClear, err);
}

void OpenThreadUbusBorderRouterDriver::RequestStatus()
{
    VerifyOrReturn(mOtbr.Resolved() && mStatus == nullptr);
    LogErrorOnFailure(Invoke("status", ByteSpan(), mStatus, &OpenThreadUbusBorderRouterDriver::OnStatusDone,
                             &OpenThreadUbusBorderRouterDriver::OnData));
}

void OpenThreadUbusBorderRouterDriver::OnStatusDone(int status, uint16_t otError)
{
    if (status != UBUS_STATUS_OK)
    {
        ChipLogError(AppServer, "otbr status failed: %s", ubus_strerror(status));
    }
}

void OpenThreadUbusBorderRouterDriver::OnOtbrResolved()
{
    PushBorderRouterName();
    RequestStatus();
    SubmitDeprovision(); // one that waited for otbr
}

void OpenThreadUbusBorderRouterDriver::OnOtbrLost()
{
    // Nothing read from otbr can be confirmed without it: the datasets are
    // unknown until it is back, rather than reported as current.
    const bool wasKnown = std::exchange(mDatasetsKnown, false);
    mBorderAgentIdValid = false;
    mActiveDataset.Clear();
    mPendingDataset.Clear();
    SetInterfaceEnabled(false);
    if (mListener != nullptr)
    {
        if (wasKnown)
        {
            mListener->OnDatasetChanged(DatasetType::kActive);
            mListener->OnDatasetChanged(DatasetType::kPending);
        }
    }

    // Requests in flight will not be answered.
    for (Request * request : { mStatus, mProvision, mDeprovision, mSetPending })
    {
        if (request != nullptr)
        {
            Abort(request);
        }
    }
}

void OpenThreadUbusBorderRouterDriver::OnData(blob_attr * msg)
{
    BlobMsgField<const char *, CHIP_CTST("DeviceRole")> deviceRole;
    BlobMsgField<ByteSpan, CHIP_CTST("BorderAgentId")> borderAgentId;
    BlobMsgField<ByteSpan, CHIP_CTST("ActiveDataset")> activeDataset;
    BlobMsgField<ByteSpan, CHIP_CTST("PendingDataset")> pendingDataset;
    BlobMsgParse(msg, deviceRole, borderAgentId, activeDataset, pendingDataset);

    if (deviceRole.has_value())
    {
        SetInterfaceEnabled(strcmp(deviceRole.value(), "disabled") != 0);
    }

    if (borderAgentId.has_value() && borderAgentId->size() == sizeof(mBorderAgentId))
    {
        const bool changed = !mBorderAgentIdValid || memcmp(mBorderAgentId, borderAgentId->data(), sizeof(mBorderAgentId)) != 0;
        memcpy(mBorderAgentId, borderAgentId->data(), sizeof(mBorderAgentId));
        mBorderAgentIdValid = true;
        if (changed && mListener != nullptr)
        {
            mListener->OnBorderAgentIdChanged(BorderAgentId(mBorderAgentId));
        }
    }

    // status carries both datasets, a notification one. An empty pending dataset
    // means that a scheduled migration has completed.
    const bool activeTaken  = activeDataset.has_value() && TakeDataset(mActiveDataset, activeDataset.value());
    const bool pendingTaken = pendingDataset.has_value() && TakeDataset(mPendingDataset, pendingDataset.value());
    const bool becameKnown  = activeTaken && !std::exchange(mDatasetsKnown, true);

    if (activeTaken && mDatasetObserver != nullptr && !mActiveDataset.IsEmpty())
    {
        mDatasetObserver(mDatasetObserverContext, mActiveDataset);
    }

    VerifyOrReturn(mListener != nullptr);
    if (activeTaken)
    {
        mListener->OnDatasetChanged(DatasetType::kActive);
    }
    if (pendingTaken || becameKnown)
    {
        mListener->OnDatasetChanged(DatasetType::kPending);
    }
}

void OpenThreadUbusBorderRouterDriver::SetInterfaceEnabled(bool enabled)
{
    mInterfaceEnabled = enabled;
    if (mListener != nullptr)
    {
        mListener->OnInterfaceEnabledChanged(enabled);
    }
}

void OpenThreadUbusBorderRouterDriver::PushBorderRouterName()
{
    VerifyOrReturn(mListener != nullptr);
    // Every unit reporting the same literal makes a mesh with more than one
    // border router unreadable. The host name is what the administrator chose
    // and what otbr already advertises this router as over mDNS.
    char hostName[kBorderRouterNameMaxLength + 1] = {};
    if (gethostname(hostName, sizeof(hostName) - 1) == 0 && hostName[0] != '\0')
    {
        mListener->OnBorderRouterNameChanged(CharSpan::fromCharString(hostName));
        return;
    }
    mListener->OnBorderRouterNameChanged("OpenThread BorderRouter"_span);
}

CHIP_ERROR OpenThreadUbusBorderRouterDriver::Invoke(const char * method, ByteSpan dataset, Request *& slot, RequestDone done,
                                                    ReplyHandler reply)
{
    VerifyOrReturnError(mOtbr.Resolved(), CHIP_ERROR_NOT_CONNECTED);
    VerifyOrReturnError(slot == nullptr, CHIP_ERROR_BUSY);

    BlobMsgBuf buf;
    if (!dataset.empty())
    {
        VerifyOrReturnError(buf.Add("dataset", dataset), CHIP_ERROR_NO_MEMORY);
    }

    // Asynchronous, so that the event loop is not blocked: otbr answers provision
    // and deprovision only once it has acted on them.
    auto request = std::make_unique<Request>();
    int status =
        ubus_invoke_async(&mUbusManager.Context(), mOtbr.ObjectID(), method, dataset.empty() ? nullptr : buf.head, &request->req);
    if (status != UBUS_STATUS_OK)
    {
        ChipLogError(AppServer, "otbr %s: %s", method, ubus_strerror(status));
        return CHIP_ERROR_INTERNAL;
    }

    request->driver      = this;
    request->slot        = &slot;
    request->done        = done;
    request->reply       = reply;
    request->req.priv    = request.get();
    request->req.data_cb = [](ubus_request * req, int type, blob_attr * msg) {
        auto * self = static_cast<Request *>(req->priv);
        ErrorField otError;
        if (BlobMsgParse(msg, otError))
        {
            self->otError = otError.value_or(kOtErrorNone);
        }
        if (self->reply != nullptr)
        {
            (self->driver->*self->reply)(msg);
        }
    };
    request->req.complete_cb = [](ubus_request * req, int ret) {
        std::unique_ptr<Request> self(static_cast<Request *>(req->priv));
        *self->slot = nullptr;
        (self->driver->*self->done)(ret, self->otError);
    };
    ubus_complete_request_async(&mUbusManager.Context(), &request->req);
    slot = request.release();
    return CHIP_NO_ERROR;
}

void OpenThreadUbusBorderRouterDriver::Abort(Request * request)
{
    ubus_abort_request(&mUbusManager.Context(), &request->req);
    request->req.complete_cb(&request->req, UBUS_STATUS_CONNECTION_FAILED);
}

} // namespace chip
