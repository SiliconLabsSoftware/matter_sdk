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

/**
 * Boot-up handshake with the camera host over MMIC (op code handshake).
 *
 * At boot the SoC announces itself once, for a host that is already running. Otherwise it waits
 * for the handshake of the host, sent when the host application starts. Both are handled on the
 * MMIC task.
 */

#pragma once

namespace HostHandshake {

// Draws the boot id. Must be called before mmic_init(), the MMIC task may answer the host right away.
void Init();

// Sends the handshake request to the host. Called once the MMIC link is up.
void Announce();

bool IsHostConnected();

} // namespace HostHandshake
