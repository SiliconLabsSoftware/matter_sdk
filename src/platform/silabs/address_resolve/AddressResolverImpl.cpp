/*
 *
 *    Copyright (c) 2026 Project CHIP Authors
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

#include <platform/silabs/address_resolve/AddressResolverImpl.h>
#include <platform/silabs/address_resolve/DirectConfig.h>
#include <lib/address_resolve/TracingStructs.h>
#include <tracing/macros.h>
#include <transport/raw/PeerAddress.h>
#include <system/SystemClock.h>
#include <platform/silabs/address_resolve/PreCommissioning.h>

#if SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE
#include <cstring>
#include <platform/CHIPDeviceLayer.h>
#endif // SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE

namespace chip {
namespace AddressResolve {
namespace Impl {
namespace {

static constexpr System::Clock::Timeout kInvalidTimeout{ System::Clock::Timeout::max() };

} // namespace

void NodeLookupHandle::ResetForLookup(System::Clock::Timestamp now, const NodeLookupRequest & request)
{
    mRequestStartTime = now;
    mRequest          = request;
    mResults          = NodeLookupResults();
}

void NodeLookupHandle::LookupResult(const ResolveResult & result)
{
    MATTER_LOG_NODE_DISCOVERED(Tracing::DiscoveryInfoType::kIntermediateResult, &GetRequest().GetPeerId(), &result);

    auto score = Dnssd::IPAddressSorter::ScoreIpAddress(result.address.GetIPAddress(), result.address.GetInterface());
    [[maybe_unused]] bool success = mResults.UpdateResults(result, score);

#if CHIP_PROGRESS_LOGGING
    char addr_string[Transport::PeerAddress::kMaxToStringSize];
    result.address.ToString(addr_string);

    const PeerId peerId = GetRequest().GetPeerId();
    if (success)
    {
        ChipLogProgress(Discovery, "%s: new best score: %u (for " ChipLogFormatPeerId ")", addr_string, to_underlying(score),
                        ChipLogValuePeerId(peerId));
    }
    else
    {
        ChipLogProgress(Discovery, "%s: score has not improved: %u (for " ChipLogFormatPeerId ")", addr_string,
                        to_underlying(score), ChipLogValuePeerId(peerId));
    }
#endif
}

System::Clock::Timeout NodeLookupHandle::NextEventTimeout(System::Clock::Timestamp now)
{
    const System::Clock::Timestamp elapsed = now - mRequestStartTime;

    if (elapsed < mRequest.GetMinLookupTime())
    {
        return mRequest.GetMinLookupTime() - elapsed;
    }

    if (HasLookupResult())
    {
        // We can get here if we got our result before our min lookup time had
        // elapsed, but time has passed between then and this attempt to re-arm
        // the timer, such that now we are past our min lookup time.  For
        // example, this can happen because the timer is a bit delayed in firing
        // but is now being re-scheduled due to a cancellation of a lookup or
        // start of a new lookup.  Or it could happen because
        // OnOperationalNodeResolved got called close to our min lookup time,
        // and we crossed that line while going through mActiveLookups and
        // before we got to calling ReArmTimer.
        //
        // In this case, we should just fire the timer ASAP, since our min
        // lookup time has elapsed and we have results.
        return System::Clock::Timeout::zero();
    }

    if (elapsed < mRequest.GetMaxLookupTime())
    {
        return mRequest.GetMaxLookupTime() - elapsed;
    }

    ChipLogError(Discovery, "Unexpected timeout: lookup should have been cleaned already.");
    return System::Clock::Timeout::zero();
}

NodeLookupAction NodeLookupHandle::NextAction(System::Clock::Timestamp now)
{
    const System::Clock::Timestamp elapsed = now - mRequestStartTime;

    ChipLogProgress(Discovery, "Checking node lookup status for " ChipLogFormatPeerId " after %lu ms",
                    ChipLogValuePeerId(mRequest.GetPeerId()), static_cast<unsigned long>(elapsed.count()));

    // We are still within the minimal search time. Wait for more results.
    if (elapsed < mRequest.GetMinLookupTime())
    {
        ChipLogProgress(Discovery, "Keeping DNSSD lookup active");
        return NodeLookupAction::KeepSearching();
    }

    // Minimal time to search reached. If any IP available, ready to return it.
    if (HasLookupResult())
    {
        auto result = TakeLookupResult();
        return NodeLookupAction::Success(result);
    }

    // Give up if the maximum search time has been reached
    if (elapsed >= mRequest.GetMaxLookupTime())
    {
        return NodeLookupAction::Error(CHIP_ERROR_TIMEOUT);
    }

    return NodeLookupAction::KeepSearching();
}

bool NodeLookupResults::UpdateResults(const ResolveResult & result, const Dnssd::IPAddressSorter::IpScore newScore)
{
    Transport::PeerAddress addressWithAdjustedInterface = result.address;
    if (!addressWithAdjustedInterface.GetIPAddress().IsIPv6LinkLocal())
    {
        // Only use the DNS-SD resolution's InterfaceID for addresses that are IPv6 LLA.
        // For all other addresses, we should rely on the device's routing table to route messages sent.
        // Forcing messages down an InterfaceId might fail. For example, in bridged networks like Thread,
        // mDNS advertisements are not usually received on the same interface the peer is reachable on.
        addressWithAdjustedInterface.SetInterface(Inet::InterfaceId::Null());
        ChipLogDetail(Discovery, "Lookup clearing interface for non LL address");
    }

    uint8_t insertAtIndex = 0;
    for (; insertAtIndex < kNodeLookupResultsLen; insertAtIndex++)
    {
        if (insertAtIndex >= count)
        {
            // This is a new entry.
            break;
        }

        auto & oldAddress = results[insertAtIndex].address;

        if (oldAddress == addressWithAdjustedInterface)
        {
            // this address is already in our list.
            return false;
        }

        auto oldScore = Dnssd::IPAddressSorter::ScoreIpAddress(oldAddress.GetIPAddress(), oldAddress.GetInterface());
        if (newScore > oldScore)
        {
            // This is a score update, it will replace a previous entry.
            break;
        }
    }

    if (insertAtIndex == kNodeLookupResultsLen)
    {
        return false;
    }

    // we are guaranteed no duplicates here:
    // - insertAtIndex MUST be with some score that is `< newScore`, so all
    //   addresses with a `newScore` were duplicate-checked

    // Move the following valid entries one level down.
    for (auto i = count; i > insertAtIndex; i--)
    {
        if (i >= kNodeLookupResultsLen)
        {
            continue;
        }

        results[i] = results[i - 1];
    }

    // If the number of valid entries is less than the size of the array there is an additional entry.
    if (count < kNodeLookupResultsLen)
    {
        count++;
    }

    auto & updatedResult  = results[insertAtIndex];
    updatedResult         = result;
    updatedResult.address = addressWithAdjustedInterface;

    return true;
}

void Resolver::OnDeliverHeldLookups(System::Layer * layer, void * context)
{
    auto * self = static_cast<Resolver *>(context);

#if SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE
    // Only linked peers are delivered: a link may have dropped since this delivery was scheduled.
    // Callbacks may change the links, so the state is re-read and the peer copied on each iteration.
    for (auto & link : self->mLinks)
    {
        if (link.state == TDState::kLinked)
        {
            const PeerId peerId = link.peerId;
            self->CompleteHeldLookups(CHIP_NO_ERROR, &peerId);
        }
    }
#else
    self->CompleteHeldLookups(CHIP_NO_ERROR);
#endif // SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE
}

void Resolver::CompleteHeldLookups(CHIP_ERROR error, const PeerId * peerFilter)
{
    // Lookups added by the callbacks stay held for the next delivery or link attempt.
    IntrusiveList<NodeLookupHandle> completing;
    for (auto it = mHeldLookups.begin(); it != mHeldLookups.end();)
    {
        NodeLookupHandle & handle = *it;
        ++it;
        if (peerFilter == nullptr || handle.GetRequest().GetPeerId() == *peerFilter)
        {
            mHeldLookups.Remove(&handle);
            completing.PushBack(&handle);
        }
    }

    while (!completing.Empty())
    {
        auto current               = completing.begin();
        const PeerId peerId        = current->GetRequest().GetPeerId();
        NodeListener * listener    = current->GetListener();
        const ResolveResult result = current->TakeLookupResult();

        // Removed before the callback so that listeners can free the handle.
        completing.Erase(current);

        if (error == CHIP_NO_ERROR)
        {
            MATTER_LOG_NODE_DISCOVERED(Tracing::DiscoveryInfoType::kResolutionDone, &peerId, &result);
            listener->OnNodeAddressResolved(peerId, result);
        }
        else
        {
            MATTER_LOG_NODE_DISCOVERY_FAILED(&peerId, error);
            ChipLogError(Discovery, "Failing held lookup for " ChipLogFormatPeerId ": %" CHIP_ERROR_FORMAT,
                         ChipLogValuePeerId(peerId), error.Format());
            listener->OnNodeAddressResolutionFailed(peerId, error);
        }
    }
}

CHIP_ERROR Resolver::LookupNode(const NodeLookupRequest & request, Impl::NodeLookupHandle & handle)
{
    MATTER_LOG_NODE_LOOKUP(&request);

    VerifyOrReturnError(mSystemLayer != nullptr, CHIP_ERROR_INCORRECT_STATE);

    handle.ResetForLookup(mTimeSource.GetMonotonicTimestamp(), request);


    auto & peerId = request.GetPeerId();
    chip::DeviceLayer::Internal::ThreadDirectPeer peer;
    CHIP_ERROR peerError = chip::DeviceLayer::Internal::PreCommissioning::GetInstance().FindPeer(peerId, peer);
    VerifyOrReturnError(peerError == CHIP_NO_ERROR || peerError == CHIP_ERROR_NOT_FOUND, peerError);
    if (peerError == CHIP_NO_ERROR)
    {
        ResolveResult result;
        result.address = peer.address;

        char addr_string[Inet::IPAddress::kMaxStringLength];
        result.address.ToString(addr_string);
        ChipLogProgress(Discovery, "Address: %s", addr_string);

        result.mrpRemoteConfig     = peer.mrpConfig;
        result.supportsTcpServer   = false;
        result.supportsTcpClient   = false;
        result.isICDOperatingAsLIT = false;

        bool waitForLink = false;
#if SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE
        ThreadDirectLink * link = AcquireLink(peerId, peer.extAddress);
        VerifyOrReturnError(link != nullptr, CHIP_ERROR_NO_MEMORY,
                            ChipLogError(Discovery, "TD: no free link slot for " ChipLogFormatPeerId, ChipLogValuePeerId(peerId)));
        ReturnErrorOnFailure(RequestLink(*link));
        waitForLink = (link->state != TDState::kLinked);
        if (waitForLink)
        {
            ChipLogProgress(Discovery, "TD: holding resolve for " ChipLogFormatPeerId " at %s until link is up",
                            ChipLogValuePeerId(peerId), addr_string);
        }
#endif // SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE

        handle.LookupResult(result);
        mHeldLookups.PushBack(&handle);

        if (!waitForLink)
        {
            // We use an async callback due to the way OperationalSessionSetup handles the retries.
            CHIP_ERROR err = mSystemLayer->ScheduleWork(OnDeliverHeldLookups, this);
            if (err != CHIP_NO_ERROR)
            {
                mHeldLookups.Remove(&handle);
                return err;
            }
        }

        return CHIP_NO_ERROR;
    }

    ReturnErrorOnFailure(Dnssd::Resolver::Instance().ResolveNodeId(peerId));
    mActiveLookups.PushBack(&handle);
    ReArmTimer();
    ChipLogProgress(Discovery, "Lookup started for " ChipLogFormatPeerId, ChipLogValuePeerId(peerId));
    return CHIP_NO_ERROR;
}

CHIP_ERROR Resolver::TryNextResult(Impl::NodeLookupHandle & handle)
{
    // Active lookups, held ones included, report their result themselves.
    VerifyOrReturnError(!handle.IsActive(), CHIP_ERROR_INCORRECT_STATE);
    VerifyOrReturnError(handle.HasLookupResult(), CHIP_ERROR_NOT_FOUND);

    auto listener = handle.GetListener();
    auto peerId   = handle.GetRequest().GetPeerId();
    auto result   = handle.TakeLookupResult();

    MATTER_LOG_NODE_DISCOVERED(Tracing::DiscoveryInfoType::kRetryDifferent, &peerId, &result);

    listener->OnNodeAddressResolved(peerId, result);
    return CHIP_NO_ERROR;
}

CHIP_ERROR Resolver::CancelLookup(Impl::NodeLookupHandle & handle, FailureCallback cancel_method)
{
    VerifyOrReturnError(handle.IsActive(), CHIP_ERROR_INVALID_ARGUMENT);

    if (mActiveLookups.Contains(&handle))
    {
        mActiveLookups.Remove(&handle);
        Dnssd::Resolver::Instance().NodeIdResolutionNoLongerNeeded(handle.GetRequest().GetPeerId());

        // Adjust any timing updates.
        ReArmTimer();
    }
    else
    {
        // Held lookup, possibly in a delivery snapshot: Remove unlinks it from whichever list holds it.
        // A Thread Direct link attempt in progress is left to finish.
        mHeldLookups.Remove(&handle);
    }

    MATTER_LOG_NODE_DISCOVERY_FAILED(&handle.GetRequest().GetPeerId(), CHIP_ERROR_CANCELLED);

    if (cancel_method == FailureCallback::Call)
    {
        handle.GetListener()->OnNodeAddressResolutionFailed(handle.GetRequest().GetPeerId(), CHIP_ERROR_CANCELLED);
    }

    // TODO: There should be some form of cancel into Dnssd::Resolver::Instance()
    //       to stop any resolution mechanism if applicable.
    //
    // Current code just removes the internal list and any callbacks of resolution will
    // be ignored. This works from the perspective of the caller of this method,
    // but may be wasteful by letting dnssd still work in the background.

    return CHIP_NO_ERROR;
}

CHIP_ERROR Resolver::Init(System::Layer * systemLayer)
{
    mSystemLayer = systemLayer;
    Dnssd::Resolver::Instance().SetOperationalDelegate(this);
    return CHIP_NO_ERROR;
}

void Resolver::Shutdown()
{
    // mSystemLayer is set in ::Init, so if it's null that means the resolver
    // has not been initialized or has already been shut down.
    VerifyOrReturn(mSystemLayer != nullptr);

    CompleteHeldLookups(CHIP_ERROR_SHUT_DOWN);
#if SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE
    mSystemLayer->CancelTimer(OnLinkTimeout, this);
    
    for (auto & link : mLinks)
    {
        link = ThreadDirectLink{};
    }
#endif // SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE

    while (mActiveLookups.begin() != mActiveLookups.end())
    {
        auto current = mActiveLookups.begin();

        const PeerId peerId     = current->GetRequest().GetPeerId();
        NodeListener * listener = current->GetListener();

        mActiveLookups.Erase(current);

        MATTER_LOG_NODE_DISCOVERY_FAILED(&peerId, CHIP_ERROR_SHUT_DOWN);

        Dnssd::Resolver::Instance().NodeIdResolutionNoLongerNeeded(peerId);
        // Failure callback only called after iterator was cleared:
        // This allows failure handlers to deallocate structures that may
        // contain the active lookup data as a member (intrusive lists members)
        listener->OnNodeAddressResolutionFailed(peerId, CHIP_ERROR_SHUT_DOWN);
    }

    // Re-arm of timer is expected to cancel any active timer as the
    // internal list of active lookups is empty at this point.
    ReArmTimer();

    mSystemLayer = nullptr;
    Dnssd::Resolver::Instance().SetOperationalDelegate(nullptr);
}

void Resolver::OnOperationalNodeResolved(const Dnssd::ResolvedNodeData & nodeData)
{
    auto it = mActiveLookups.begin();
    while (it != mActiveLookups.end())
    {
        auto current = it;
        it++;
        if (current->GetRequest().GetPeerId() != nodeData.operationalData.peerId)
        {
            continue;
        }

        ResolveResult result;

        result.address.SetPort(nodeData.resolutionData.port);
        result.address.SetInterface(nodeData.resolutionData.interfaceId);
        result.mrpRemoteConfig   = nodeData.resolutionData.GetRemoteMRPConfig();
        result.supportsTcpClient = nodeData.resolutionData.supportsTcpClient;
        result.supportsTcpServer = nodeData.resolutionData.supportsTcpServer;

        if (nodeData.resolutionData.isICDOperatingAsLIT.has_value())
        {
            result.isICDOperatingAsLIT = *(nodeData.resolutionData.isICDOperatingAsLIT);
        }

        for (size_t i = 0; i < nodeData.resolutionData.numIPs; i++)
        {
#if !INET_CONFIG_ENABLE_IPV4
            if (!nodeData.resolutionData.ipAddress[i].IsIPv6())
            {
                ChipLogError(Discovery, "Skipping IPv4 address during operational resolve.");
                continue;
            }
#endif
            result.address.SetIPAddress(nodeData.resolutionData.ipAddress[i]);
            current->LookupResult(result);
        }

        HandleAction(current);
    }

    ReArmTimer();
}

void Resolver::HandleAction(IntrusiveList<NodeLookupHandle>::Iterator & current)
{
    const NodeLookupAction action = current->NextAction(mTimeSource.GetMonotonicTimestamp());

    if (action.Type() == NodeLookupResult::kKeepSearching)
    {
        // No change in iterator
        return;
    }

    // final result, handle either success or failure
    const PeerId peerId     = current->GetRequest().GetPeerId();
    NodeListener * listener = current->GetListener();
    mActiveLookups.Erase(current);

    Dnssd::Resolver::Instance().NodeIdResolutionNoLongerNeeded(peerId);

    // ensure action is taken AFTER the current current lookup is marked complete
    // This allows failure handlers to deallocate structures that may
    // contain the active lookup data as a member (intrusive lists members)
    switch (action.Type())
    {
    case NodeLookupResult::kLookupError:
        MATTER_LOG_NODE_DISCOVERY_FAILED(&peerId, action.ErrorResult());
        listener->OnNodeAddressResolutionFailed(peerId, action.ErrorResult());
        break;
    case NodeLookupResult::kLookupSuccess:
        MATTER_LOG_NODE_DISCOVERED(Tracing::DiscoveryInfoType::kResolutionDone, &peerId, &action.ResolveResult());
        listener->OnNodeAddressResolved(peerId, action.ResolveResult());
        break;
    default:
        ChipLogError(Discovery, "Unexpected lookup state (not success or fail).");
        break;
    }
}

void Resolver::HandleTimer()
{
    auto it = mActiveLookups.begin();
    while (it != mActiveLookups.end())
    {
        auto current = it;
        it++;

        HandleAction(current);
    }

    ReArmTimer();
}

void Resolver::OnOperationalNodeResolutionFailed(const PeerId & peerId, CHIP_ERROR error)
{
    auto it = mActiveLookups.begin();
    while (it != mActiveLookups.end())
    {
        auto current = it;
        it++;
        if (current->GetRequest().GetPeerId() != peerId)
        {
            continue;
        }

        NodeListener * listener = current->GetListener();
        mActiveLookups.Erase(current);

        Dnssd::Resolver::Instance().NodeIdResolutionNoLongerNeeded(peerId);

        // Failure callback only called after iterator was cleared:
        // This allows failure handlers to deallocate structures that may
        // contain the active lookup data as a member (intrusive lists members)
        listener->OnNodeAddressResolutionFailed(peerId, error);
    }
    ReArmTimer();
}

void Resolver::ReArmTimer()
{
    mSystemLayer->CancelTimer(&OnResolveTimer, static_cast<void *>(this));

    System::Clock::Timestamp now = mTimeSource.GetMonotonicTimestamp();

    System::Clock::Timeout nextTimeout = kInvalidTimeout;
    for (auto & activeLookup : mActiveLookups)
    {
        System::Clock::Timeout timeout = activeLookup.NextEventTimeout(now);

        if (timeout < nextTimeout)
        {
            nextTimeout = timeout;
        }
    }

    if (nextTimeout == kInvalidTimeout)
    {
        // Generally this is only expected when no active lookups exist
        return;
    }

    CHIP_ERROR err = mSystemLayer->StartTimer(nextTimeout, &OnResolveTimer, static_cast<void *>(this));
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(Discovery, "Timer schedule error %s assumed permanent", err.AsString());

        // Clear out all active lookups: without timers there is no guarantee of success
        auto it = mActiveLookups.begin();
        while (it != mActiveLookups.end())
        {
            const PeerId peerId     = it->GetRequest().GetPeerId();
            NodeListener * listener = it->GetListener();

            mActiveLookups.Erase(it);
            it = mActiveLookups.begin();

            Dnssd::Resolver::Instance().NodeIdResolutionNoLongerNeeded(peerId);
            // Callback only called after active lookup is cleared
            // This allows failure handlers to deallocate structures that may
            // contain the active lookup data as a member (intrusive lists members)
            listener->OnNodeAddressResolutionFailed(peerId, err);
        }
    }
}

} // namespace Impl

#if SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE
namespace Impl {

Resolver::ThreadDirectLink * Resolver::FindLink(const otExtAddress & extAddress)
{
    for (auto & link : mLinks)
    {
        if (memcmp(link.extAddress.m8, extAddress.m8, sizeof(extAddress.m8)) == 0)
        {
            return &link;
        }
    }
    return nullptr;
}

Resolver::ThreadDirectLink * Resolver::AcquireLink(const PeerId & peerId, const otExtAddress & extAddress)
{
    ThreadDirectLink * idle = nullptr;
    for (auto & link : mLinks)
    {
        if (link.peerId == peerId)
        {
            return &link;
        }
        if (idle == nullptr && link.state == TDState::kIdle && !HasHeldLookups(link.peerId))
        {
            idle = &link;
        }
    }
    // Lookups of an idle link are waiting for OnFailIdleLinkLookups, so only an empty slot is reassigned.
    VerifyOrReturnValue(idle != nullptr, nullptr);
    idle->peerId     = peerId;
    idle->extAddress = extAddress;
    return idle;
}

CHIP_ERROR Resolver::RequestLink(ThreadDirectLink & link)
{
    switch (link.state)
    {
    case TDState::kLinking:
    case TDState::kWakePending:
        return CHIP_NO_ERROR;

    case TDState::kLinked:
        // An unknown OpenThread state keeps the link; a lost link shows up as a failed send.
        VerifyOrReturnError(DeviceLayer::ThreadStackMgrImpl().VerifyThreadDirectConnected(link.extAddress) ==
                                CHIP_ERROR_NOT_CONNECTED,
                            CHIP_NO_ERROR);
        ChipLogError(Discovery, "TD: link to " ChipLogFormatPeerId " lost without an unlinked event",
                     ChipLogValuePeerId(link.peerId));
        link.state = TDState::kIdle;
        break;

    case TDState::kIdle:
        if (DeviceLayer::ThreadStackMgrImpl().VerifyThreadDirectConnected(link.extAddress) == CHIP_NO_ERROR)
        {
            ChipLogError(Discovery, "TD: link to " ChipLogFormatPeerId " up without a linked event",
                         ChipLogValuePeerId(link.peerId));
            SetLinked(link);
            return CHIP_NO_ERROR;
        }
        break;
    }

    if (IsLinkAttemptInProgress())
    {
        link.state = TDState::kWakePending;
        return CHIP_NO_ERROR;
    }

    CHIP_ERROR err = StartWake(link);
    if (err != CHIP_NO_ERROR)
    {
        // Lookups still held from before a lost link cannot be delivered either.
        SetLinkFailed(link, err);
    }
    return err;
}

bool Resolver::IsLinkAttemptInProgress() const
{
    for (const auto & link : mLinks)
    {
        if (link.state == TDState::kLinking)
        {
            return true;
        }
    }
    return false;
}

CHIP_ERROR Resolver::StartWake(ThreadDirectLink & link)
{
    ReturnErrorOnFailure(DeviceLayer::ThreadStackMgrImpl().ThreadDirectSendWakeup(link.extAddress));
    // Without the timer a lost outcome would block every other peer's wake; a late linked event is still handled.
    ReturnErrorOnFailure(mSystemLayer->StartTimer(System::Clock::Milliseconds32(CHIP_DEVICE_CONFIG_THREAD_DIRECT_LINK_TIMEOUT_MS),
                                                  OnLinkTimeout, this));
    link.state = TDState::kLinking;
    ChipLogProgress(Discovery, "TD: waking " ChipLogFormatPeerId, ChipLogValuePeerId(link.peerId));
    return CHIP_NO_ERROR;
}

void Resolver::StartNextPendingWake()
{
    for (auto & link : mLinks)
    {
        // Re-checked each pass: failure callbacks may have started a wake of their own.
        VerifyOrReturn(!IsLinkAttemptInProgress());
        if (link.state != TDState::kWakePending)
        {
            continue;
        }
        CHIP_ERROR err = StartWake(link);
        if (err != CHIP_NO_ERROR)
        {
            SetLinkFailed(link, err);
        }
    }
}

void Resolver::SetLinked(ThreadDirectLink & link)
{
    link.state = TDState::kLinked;
    ChipLogProgress(Discovery, "TD: linked to " ChipLogFormatPeerId, ChipLogValuePeerId(link.peerId));
    // Copy: the observer may cause the slot to be reused.
    const PeerId peerId = link.peerId;
    if (mLinkObserver != nullptr)
    {
        mLinkObserver->OnThreadDirectLinkUp(peerId);
    }

    CHIP_ERROR err = mSystemLayer->ScheduleWork(OnDeliverHeldLookups, this);
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(Discovery, "Failed to schedule held lookups: %" CHIP_ERROR_FORMAT, err.Format());
        CompleteHeldLookups(err, &peerId);
    }
}

void Resolver::SetLinkFailed(ThreadDirectLink & link, CHIP_ERROR error)
{
    link.state = TDState::kIdle;
    link.error = error;
    ChipLogError(Discovery, "TD: link to " ChipLogFormatPeerId " failed: %" CHIP_ERROR_FORMAT, ChipLogValuePeerId(link.peerId),
                 error.Format());

    // Failed from a scheduled callback, as this may run inside LookupNode.
    CHIP_ERROR err = mSystemLayer->ScheduleWork(OnFailIdleLinkLookups, this);
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(Discovery, "Failed to schedule failing held lookups: %" CHIP_ERROR_FORMAT, err.Format());
        const PeerId peerId = link.peerId;
        CompleteHeldLookups(error, &peerId);
    }
}

void Resolver::OnFailIdleLinkLookups(System::Layer *, void * context)
{
    auto * self = static_cast<Resolver *>(context);
    VerifyOrReturn(self->mSystemLayer != nullptr);
    // A link that left kIdle since then (new attempt) keeps its lookups held for that attempt.
    for (auto & link : self->mLinks)
    {
        if (link.state == TDState::kIdle)
        {
            const PeerId peerId = link.peerId;
            self->CompleteHeldLookups(link.error, &peerId);
        }
    }
}

bool Resolver::HasHeldLookups(const PeerId & peerId)
{
    for (auto & handle : mHeldLookups)
    {
        if (handle.GetRequest().GetPeerId() == peerId)
        {
            return true;
        }
    }
    return false;
}

void Resolver::OnLinkTimeout(System::Layer *, void * context)
{
    auto * self = static_cast<Resolver *>(context);
    VerifyOrReturn(self->mSystemLayer != nullptr);
    for (auto & link : self->mLinks)
    {
        if (link.state == TDState::kLinking)
        {
            // OpenThread is not aborted: if it is still busy, the next wake fails and its lookups are failed.
            self->SetLinkFailed(link, CHIP_ERROR_TIMEOUT);
            break;
        }
    }
    self->StartNextPendingWake();
}

void Resolver::OnThreadDirectLinked(const otExtAddress & extAddress)
{
    // OpenThread keeps reporting events after Shutdown().
    VerifyOrReturn(mSystemLayer != nullptr);

    // Only the resolver starts link attempts, so the peer already has a slot.
    ThreadDirectLink * link = FindLink(extAddress);
    VerifyOrReturn(link != nullptr && link->state != TDState::kLinked);

    if (link->state == TDState::kLinking)
    {
        mSystemLayer->CancelTimer(OnLinkTimeout, this);
    }
    SetLinked(*link);
    StartNextPendingWake();
}

void Resolver::OnThreadDirectUnlinked(const otExtAddress & extAddress)
{
    VerifyOrReturn(mSystemLayer != nullptr);

    ThreadDirectLink * link = FindLink(extAddress);
    VerifyOrReturn(link != nullptr);

    // A link attempt, pending or in progress, ends with a linked or link failed event; this one belongs to the
    // previous link. The link down policy would release the session setups waiting for the attempt, so it is not
    // applied: stale sessions are marked defunct on link up.
    if (link->state == TDState::kLinking || link->state == TDState::kWakePending)
    {
        ChipLogProgress(Discovery, "TD unlinked while a link attempt is pending or in progress, ignoring");
        return;
    }

    ChipLogProgress(Discovery, "TD: unlinked from " ChipLogFormatPeerId, ChipLogValuePeerId(link->peerId));
    const PeerId peerId = link->peerId;
    if (link->state == TDState::kLinked)
    {
        SetLinkFailed(*link, CHIP_ERROR_NOT_CONNECTED);
    }
    if (mLinkObserver != nullptr)
    {
        mLinkObserver->OnThreadDirectLinkDown(peerId);
    }
}

void Resolver::OnThreadDirectLinkFailed(const otExtAddress & extAddress)
{
    VerifyOrReturn(mSystemLayer != nullptr);

    ThreadDirectLink * link = FindLink(extAddress);
    // Without peer information OpenThread failures are attributed to the last wake target, which may be unrelated.
    VerifyOrReturn(link != nullptr && link->state == TDState::kLinking,
                   ChipLogProgress(Discovery, "TD link failed outside a link attempt, ignoring"));

    mSystemLayer->CancelTimer(OnLinkTimeout, this);
    SetLinkFailed(*link, CHIP_ERROR_TIMEOUT);
    StartNextPendingWake();
}

} // namespace Impl
#endif // SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE

Resolver & Resolver::Instance()
{
    static Impl::Resolver gResolver;
    return gResolver;
}

} // namespace AddressResolve
} // namespace chip
