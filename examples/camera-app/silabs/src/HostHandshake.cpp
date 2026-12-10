/*
 *
 *    Copyright (c) 2026 Project CHIP Authors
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

#include "HostHandshake.h"

#include "mmic.h"
#include "mmic_task.h"

#include <crypto/RandUtils.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/logging/CHIPLogging.h>

#include <atomic>
#include <cstdlib>
#include <cstring>

namespace {

uint32_t sBootId = 0;

// Written by the MMIC task only.
std::atomic<bool> sHostConnected{ false };
uint32_t sHostBootId = 0;

void OnHostHandshake(const uint8_t * payload, uint16_t payloadLen)
{
    VerifyOrReturn(payloadLen >= sizeof(handshake_t));

    handshake_t received;
    memcpy(&received, payload, sizeof(received));

    const bool wasConnected = sHostConnected.load();
    if (wasConnected && received.bootId == sHostBootId)
    {
        return;
    }
    if (wasConnected)
    {
        ChipLogProgress(AppServer, "Camera host restart detected");
    }
    sHostBootId = received.bootId;
    sHostConnected.store(true);
    ChipLogProgress(AppServer, "Camera host handshake successful");
}

} // namespace

namespace HostHandshake {

void Init()
{
    sBootId = chip::Crypto::GetRandU32();
}

void Announce()
{
    handshake_t request = { .bootId = sBootId };
    uint8_t * frame     = nullptr;
    size_t frameSize    = 0;
    uint8_t err         = mmic_serialize_packet(MMIC_HEADER_CMD, handshake, &request, sizeof(request), &frame, &frameSize);
    if (err == MMIC_ERROR_OK)
    {
        err = mmic_send_frame(frame, static_cast<uint16_t>(frameSize));
        free(frame);
    }
    if (err != MMIC_ERROR_OK)
    {
        ChipLogError(AppServer, "Camera host handshake not sent: error %u", err);
        return;
    }
    ChipLogProgress(AppServer, "Waiting for the camera host handshake");
}

bool IsHostConnected()
{
    return sHostConnected.load();
}

} // namespace HostHandshake

// Handshake request of the host, sent when the host application starts.
uint8_t mmic_app_handle_command(mmic_command_id_e opcode, const uint8_t * payload, uint16_t payloadLen, uint8_t ** response,
                                size_t * packetSize)
{
    VerifyOrReturnError(opcode == handshake, MMIC_ERROR_NOT_IMPLEMENTED);
    VerifyOrReturnError(payloadLen >= sizeof(handshake_t), MMIC_ERROR_INVALID_PACKET);

    OnHostHandshake(payload, payloadLen);

    handshake_t answer = { .bootId = sBootId };
    return mmic_serialize_packet(MMIC_HEADER_ANS, handshake, &answer, sizeof(answer), response, packetSize);
}

// Answer of the host to the handshake sent at boot.
void mmic_app_handle_answer(mmic_command_id_e opcode, const uint8_t * payload, uint16_t payloadLen)
{
    if (opcode == handshake)
    {
        OnHostHandshake(payload, payloadLen);
    }
}
