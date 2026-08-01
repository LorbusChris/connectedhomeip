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

#pragma once

#include "UbusManager.h"

#include <lib/support/ThreadOperationalDataset.h>
#include <platform/ThreadBorderRouterDriver.h>
#include <system/SystemLayer.h>

struct blob_attr;

namespace chip {

// Drives the otbr-agent of OpenWrt's openthread-br package over ubus.
class OpenThreadUbusBorderRouterDriver final : public DeviceLayer::ThreadBorderRouterDriver
{
public:
    using ActiveDatasetObserver = void (*)(void * context, const Thread::OperationalDataset & dataset);

    OpenThreadUbusBorderRouterDriver(ubus::UbusManager & ubusManager) : mUbusManager(ubusManager) {}

    // Starts tracking otbr. Requires an initialized UbusManager.
    void Init();

    // Called whenever otbr states the active dataset, both in the initial
    // snapshot and for later changes, and including the empty dataset that
    // means the node is no longer on a network. A dataset already stated is
    // replayed immediately; nothing is reported before otbr has said anything.
    void SetActiveDatasetObserver(ActiveDatasetObserver observer, void * context)
    {
        mDatasetObserver        = observer;
        mDatasetObserverContext = context;
        if (observer != nullptr && mDatasetsKnown)
        {
            observer(context, mActiveDataset);
        }
    }

    void OnStartup(Listener & listener) override;
    void OnShutdown(Listener & listener) override;

    uint16_t GetThreadVersion() override { return /* Thread 1.4.0 */ 5; }
    CHIP_ERROR GetDataset(Thread::OperationalDataset & dataset, DatasetType type) override;
    CHIP_ERROR SetActiveDataset(Thread::OperationalDatasetView dataset, CompletionCallback::Owned onComplete) override;
    CHIP_ERROR ClearActiveDataset(CompletionCallback::Owned onComplete) override;

    // otbr's set_pending sends MGMT_PENDING_SET, so a running network can be migrated.
    bool SupportsSetPendingDataset() override { return true; }
    CHIP_ERROR SetPendingDataset(Thread::OperationalDatasetView dataset, CompletionCallback::Owned onComplete) override;

private:
    struct Request;
    using RequestDone  = void (OpenThreadUbusBorderRouterDriver::*)(int status, uint16_t otError);
    using ReplyHandler = void (OpenThreadUbusBorderRouterDriver::*)(blob_attr * msg);

    CHIP_ERROR Invoke(const char * method, ByteSpan dataset, Request *& slot, RequestDone done, ReplyHandler reply = nullptr);
    void Abort(Request * request);

    void OnOtbrResolved();
    void OnOtbrLost();
    void OnData(blob_attr * msg);
    void SetInterfaceEnabled(bool enabled);
    void PushBorderRouterName();

    void RequestStatus();
    void OnStatusDone(int status, uint16_t otError);
    void OnProvisionDone(int status, uint16_t otError);
    void SubmitDeprovision();
    void OnDeprovisionDone(int status, uint16_t otError);
    void OnSetPendingDone(int status, uint16_t otError);
    static void RetryDeprovision(System::Layer * layer, void * self);

    ubus::UbusManager & mUbusManager;
    ubus::UbusWatch mOtbr{ "otbr", this };
    Listener * mListener = nullptr;
    ActiveDatasetObserver mDatasetObserver = nullptr;
    void * mDatasetObserverContext         = nullptr;

    // Thread runs on the interface unless otbr reports the disabled role,
    // which threadstop leaves behind with the dataset still configured.
    bool mInterfaceEnabled = false;

    bool mBorderAgentIdValid = false;
    uint8_t mBorderAgentId[kBorderAgentIdLength];

    // Whether otbr has stated its datasets since it appeared. Until then
    // GetDataset() fails rather than report a missing dataset.
    bool mDatasetsKnown = false;
    Thread::OperationalDataset mActiveDataset;
    Thread::OperationalDataset mPendingDataset;

    // otbr invocations in flight; at most one of each.
    Request * mStatus      = nullptr;
    Request * mProvision   = nullptr;
    Request * mDeprovision = nullptr;
    Request * mSetPending  = nullptr;

    // Completions of the cluster's operations in flight.
    Callback::Cancelable * mActivation    = nullptr;
    Callback::Cancelable * mClear         = nullptr;
    Callback::Cancelable * mPendingUpdate = nullptr;

    // The dataset of the provision in flight.
    Thread::OperationalDataset mProvisioningDataset;
    // A deprovision still to be sent: otbr is away, busy, or a provision it
    // has to follow is in flight.
    bool mDeprovisionWanted = false;
};

} // namespace chip
