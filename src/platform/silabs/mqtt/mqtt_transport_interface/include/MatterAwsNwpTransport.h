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
 * @file MatterAwsNwpTransport.h
 * @brief Matter AWS NWP transport over Paho dual-stack Network APIs.
 *
 * MQTT protocol stays on the host (Paho MQTTClient). This layer owns NWP
 * TCP/TLS: NetworkInit/Disconnect from paho_mqtt_embedded_dual_stack, plus
 * AWS credential store + SO_CERT_INDEX on the Si91x socket.
 *
 * Public surface mirrors thermostat/mqtt_client network usage (Network *).
 */

#ifndef MATTER_AWS_NWP_TRANSPORT_H
#define MATTER_AWS_NWP_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Inside extern "C" so CMSIS (via sl_utility) is safe in C++ TUs — same as mqtt_client.h. */
#include "MQTTSi91x_dual_stack.h"

#ifndef MATTER_AWS_NWP_CERT_INDEX
#define MATTER_AWS_NWP_CERT_INDEX 0
#endif

/**
 * @brief Maximum hostname length per RFC 1035 (FQDN).
 */
#ifndef MATTER_AWS_NWP_MAX_HOSTNAME_LEN
#define MATTER_AWS_NWP_MAX_HOSTNAME_LEN 253
#endif

/**
 * @brief Initialize Paho Network read/write/disconnect callbacks.
 *
 * Same role as NetworkInit() in thermostat mqtt_client ProcessInit path.
 */
int MatterAwsNwp_NetworkInit(Network * network);

/**
 * @brief Load CA + device cert + private key into the NWP credential store.
 *
 * Uses @ref MATTER_AWS_NWP_CERT_INDEX. Incomplete PEM inputs leave TLS off.
 *
 * @return SL_NETWORK_SUCCESS (0) on success, or a negative error code.
 */
int MatterAwsNwp_SSLConfigure(const uint8_t * ca, size_t ca_len, const uint8_t * privkey, size_t privkey_len,
                              const uint8_t * privkey_pass, size_t privkey_pass_len, const uint8_t * cert, size_t cert_len);

/**
 * @brief Resolve @p host and open an NWP TCP(/TLS) socket into @p network.
 *
 * Does not call sl_paho_network_connect(); uses NetworkInit callbacks and
 * sl_si91x_* so SO_CERT_INDEX can be applied after TLS enable and before connect.
 *
 * @param network   Initialized via MatterAwsNwp_NetworkInit.
 * @param host      Broker hostname or IPv4 literal.
 * @param hostLen   Length of @p host (not including NUL).
 * @param dst_port  Broker port (e.g. 8883).
 * @param src_port  Local bind port (0 = ephemeral), same idea as mqtt_client clientPort.
 * @param ssl       true to enable NWP TLS (requires a prior successful SSLConfigure for AWS).
 *
 * @return SL_NETWORK_SUCCESS (0) on success, or a negative sl_paho / network error code.
 */
int MatterAwsNwp_NetworkConnect(Network * network, const char * host, size_t hostLen, uint16_t dst_port, uint16_t src_port,
                                bool ssl);

/**
 * @brief Close the NWP socket (Paho NetworkDisconnect).
 */
void MatterAwsNwp_NetworkDisconnect(Network * network);

#ifdef __cplusplus
}
#endif

#endif /* MATTER_AWS_NWP_TRANSPORT_H */
