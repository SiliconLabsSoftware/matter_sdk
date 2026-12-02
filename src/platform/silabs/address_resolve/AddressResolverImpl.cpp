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
    // The link may have dropped since this delivery was scheduled.
    VerifyOrReturn(self->mLinkState == TDState::kLinked);
#endif // SL_USE_THREAD_DIRECT && OPENTHREAD_CONFIG_THREAD_DIRECT_WAKE_INITIATOR_ENABLE
    self->CompleteHeldLookups(CHIP_NO_ERROR);
}

void Resolver::CompleteHeldLookups(CHIP_ERROR error)
{
    // Lookups added by the callbacks stay held for the next delivery or link attempt.
    IntrusiveList<NodeLookupHandle> completing;
    while (!mHeldLookups.Empty())
    {
        NodeLookupHandle & handle = *mHeldLookups.begin();
        mHeldLookups.Remove(&handle);
        completing.PushBack(&handle);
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
        // A single peer is provisioned, so it owns the single link.
        mLinkPeerId = peerId;
        ReturnErrorOnFailure(RequestLink(peer.extAddress));
        waitForLink = (mLinkState != TDState::kLinked);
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
    mLinkPeerId = PeerId();
    mLinkState  = TDState::kIdle;
    mLinkError  = CHIP_ERROR_NOT_CONNECTED;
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

bool Resolver::IsLinkPeer(const otExtAddress & extAddress) const
{
    DeviceLayer::Internal::ThreadDirectPeer peer;
    VerifyOrReturnValue(DeviceLayer::Internal::PreCommissioning::GetInstance().FindPeer(mLinkPeerId, peer) == CHIP_NO_ERROR, false);
    return memcmp(peer.extAddress.m8, extAddress.m8, sizeof(extAddress.m8)) == 0;
}

CHIP_ERROR Resolver::RequestLink(const otExtAddress & extAddress)
{
    switch (mLinkState)
    {
    case TDState::kLinking:
        return CHIP_NO_ERROR;

    case TDState::kLinked:
        // An unknown OpenThread state keeps the link; a lost link shows up as a failed send.
        VerifyOrReturnError(DeviceLayer::ThreadStackMgrImpl().VerifyThreadDirectConnected(extAddress) == CHIP_ERROR_NOT_CONNECTED,
                            CHIP_NO_ERROR);
        ChipLogError(Discovery, "TD: link to " ChipLogFormatPeerId " lost without an unlinked event",
                     ChipLogValuePeerId(mLinkPeerId));
        mLinkState = TDState::kIdle;
        break;

    case TDState::kIdle:
        if (DeviceLayer::ThreadStackMgrImpl().VerifyThreadDirectConnected(extAddress) == CHIP_NO_ERROR)
        {
            ChipLogError(Discovery, "TD: link to " ChipLogFormatPeerId " up without a linked event",
                         ChipLogValuePeerId(mLinkPeerId));
            SetLinked();
            return CHIP_NO_ERROR;
        }
        break;
    }

    CHIP_ERROR err = DeviceLayer::ThreadStackMgrImpl().ThreadDirectSendWakeup(extAddress);
    if (err == CHIP_NO_ERROR)
    {
        // Without the timer a lost outcome would leave the lookups held; a late linked event is still handled.
        err = mSystemLayer->StartTimer(System::Clock::Milliseconds32(CHIP_DEVICE_CONFIG_THREAD_DIRECT_LINK_TIMEOUT_MS),
                                       OnLinkTimeout, this);
    }
    if (err != CHIP_NO_ERROR)
    {
        // Lookups still held from before a lost link cannot be delivered either.
        SetLinkFailed(err);
        return err;
    }

    mLinkState = TDState::kLinking;
    ChipLogProgress(Discovery, "TD: waking " ChipLogFormatPeerId, ChipLogValuePeerId(mLinkPeerId));
    return CHIP_NO_ERROR;
}

void Resolver::SetLinked()
{
    mLinkState = TDState::kLinked;
    ChipLogProgress(Discovery, "TD: linked to " ChipLogFormatPeerId, ChipLogValuePeerId(mLinkPeerId));

    CHIP_ERROR err = mSystemLayer->ScheduleWork(OnDeliverHeldLookups, this);
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(Discovery, "Failed to schedule held lookups: %" CHIP_ERROR_FORMAT, err.Format());
        CompleteHeldLookups(err);
    }
}

void Resolver::SetLinkFailed(CHIP_ERROR error)
{
    mLinkState = TDState::kIdle;
    mLinkError = error;
    ChipLogError(Discovery, "TD: link to " ChipLogFormatPeerId " failed: %" CHIP_ERROR_FORMAT, ChipLogValuePeerId(mLinkPeerId),
                 error.Format());

    // Failed from a scheduled callback, as this may run inside LookupNode.
    CHIP_ERROR err = mSystemLayer->ScheduleWork(OnFailHeldLookups, this);
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(Discovery, "Failed to schedule failing held lookups: %" CHIP_ERROR_FORMAT, err.Format());
        CompleteHeldLookups(error);
    }
}

void Resolver::OnFailHeldLookups(System::Layer *, void * context)
{
    auto * self = static_cast<Resolver *>(context);
    // A new link attempt started since then keeps the lookups held for that attempt.
    VerifyOrReturn(self->mSystemLayer != nullptr && self->mLinkState == TDState::kIdle);
    self->CompleteHeldLookups(self->mLinkError);
}

void Resolver::OnLinkTimeout(System::Layer *, void * context)
{
    auto * self = static_cast<Resolver *>(context);
    VerifyOrReturn(self->mSystemLayer != nullptr && self->mLinkState == TDState::kLinking);
    // OpenThread is not aborted: if it is still busy, the next wake fails and its lookups are failed.
    self->SetLinkFailed(CHIP_ERROR_TIMEOUT);
}

void Resolver::OnThreadDirectLinked(const otExtAddress & extAddress)
{
    // OpenThread keeps reporting events after Shutdown().
    VerifyOrReturn(mSystemLayer != nullptr);
    VerifyOrReturn(mLinkState != TDState::kLinked && IsLinkPeer(extAddress));

    if (mLinkState == TDState::kLinking)
    {
        mSystemLayer->CancelTimer(OnLinkTimeout, this);
    }
    SetLinked();
}

void Resolver::OnThreadDirectUnlinked(const otExtAddress & extAddress)
{
    VerifyOrReturn(mSystemLayer != nullptr);
    VerifyOrReturn(IsLinkPeer(extAddress));

    // A link attempt ends with a linked or link failed event; this one belongs to the previous link. The link down
    // policy would release the session setup waiting for the attempt, so it is not applied.
    if (mLinkState == TDState::kLinking)
    {
        ChipLogProgress(Discovery, "TD unlinked while a link attempt is in progress, ignoring");
        return;
    }

    ChipLogProgress(Discovery, "TD: unlinked from " ChipLogFormatPeerId, ChipLogValuePeerId(mLinkPeerId));
    if (mLinkState == TDState::kLinked)
    {
        SetLinkFailed(CHIP_ERROR_NOT_CONNECTED);
    }
    if (mLinkObserver != nullptr)
    {
        mLinkObserver->OnThreadDirectLinkDown(mLinkPeerId);
    }
}

void Resolver::OnThreadDirectLinkFailed(const otExtAddress & extAddress)
{
    VerifyOrReturn(mSystemLayer != nullptr);
    // Without peer information OpenThread failures are attributed to the last wake target, which may be unrelated.
    VerifyOrReturn(mLinkState == TDState::kLinking && IsLinkPeer(extAddress),
                   ChipLogProgress(Discovery, "TD link failed outside a link attempt, ignoring"));

    mSystemLayer->CancelTimer(OnLinkTimeout, this);
    SetLinkFailed(CHIP_ERROR_TIMEOUT);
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
