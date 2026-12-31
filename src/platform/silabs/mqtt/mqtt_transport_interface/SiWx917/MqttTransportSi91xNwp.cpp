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
 * @file MqttTransportSi91xNwp.cpp
 * @brief Matter AWS NWP transport using Paho dual-stack Network APIs.
 *
 * - NetworkInit / NetworkDisconnect from paho_mqtt_embedded_dual_stack
 * - Connect path uses sl_si91x_* (not sl_paho_network_connect) so TLS 1.2 +
 *   SO_CERT_INDEX can be set after socket create and before connect
 * - Credentials loaded via sl_net_set_credential (same as prior NWP transport)
 */

#include "MatterAwsNwpTransport.h"

#include "sl_constants.h"
#include "sl_ip_types.h"
#include "sl_net.h"
#include "sl_net_constants.h"
#include "sl_net_dns.h"
#include "sl_si91x_constants.h"
#include "sl_si91x_socket.h"
#include "sl_si91x_socket_constants.h"
#include "sl_si91x_socket_types.h"
#include "sl_si91x_socket_utility.h"
#include "sl_status.h"

#include <lib/support/logging/CHIPLogging.h>

/* Use Si91x errno only — lwip/errno.h remaps ECONNREFUSED to 111 and can hide the real NWP error. */
#include "errno.h"

#include <cstring>

#ifndef SL_SI91X_SOL_SOCKET
#define SL_SI91X_SOL_SOCKET 1
#endif

#ifndef MATTER_AWS_NWP_DNS_TIMEOUT_SEC
#define MATTER_AWS_NWP_DNS_TIMEOUT_SEC 5u
#endif

#ifndef MATTER_AWS_NWP_DNS_RETRY_COUNT
#define MATTER_AWS_NWP_DNS_RETRY_COUNT 1u
#endif

namespace {

uint8_t sCertIndex   = MATTER_AWS_NWP_CERT_INDEX;
bool sTlsConfigured  = false;

/* Idle timeout returns 0 so Paho MQTTYield can poll (same idea as dual-stack sli_paho_mqtt_tcp_read). */
int MatterAwsNwpMqttRead(Network * n, unsigned char * buffer, int len, int timeout_ms)
{
    sl_si91x_time_value timeout;
    timeout.tv_sec  = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;

    sl_si91x_setsockopt(n->socket, SL_SI91X_SOL_SOCKET, SL_SI91X_SO_RCVTIME, &timeout, sizeof(timeout));

    int total_bytes_read = 0;
    while (total_bytes_read < len)
    {
        int rc = sl_si91x_recv(n->socket, &buffer[total_bytes_read], (len - total_bytes_read), 0);
        if (rc == -1)
        {
            const int err = errno;
            if (err == EAGAIN || err == EWOULDBLOCK || err == ETIMEDOUT)
            {
                break;
            }
            if (err != ENOTCONN && err != ECONNRESET)
            {
                total_bytes_read = -1;
            }
            break;
        }
        if (rc == 0)
        {
            total_bytes_read = 0;
            break;
        }
        total_bytes_read += rc;
    }
    return total_bytes_read;
}

int ResolveBrokerIpv4(const char * host, size_t hostLen, sl_ip_address_t * outIp)
{
    if (host == nullptr || outIp == nullptr || hostLen == 0 || hostLen > MATTER_AWS_NWP_MAX_HOSTNAME_LEN)
    {
        return SL_NETWORK_ERR_NULL_ADDRESS;
    }

    char hostname[MATTER_AWS_NWP_MAX_HOSTNAME_LEN + 1];
    memcpy(hostname, host, hostLen);
    hostname[hostLen] = '\0';

    memset(outIp, 0, sizeof(*outIp));
    outIp->type = SL_IPV4;

    if (sl_net_inet_addr(hostname, reinterpret_cast<uint32_t *>(&outIp->ip.v4.value)) == SL_STATUS_OK)
    {
        ChipLogProgress(DeviceLayer, "[MatterAws NWP] using broker IP %s", hostname);
        return SL_NETWORK_SUCCESS;
    }

    const sl_status_t status = sl_net_dns_resolve_hostname_v2(hostname, MATTER_AWS_NWP_DNS_TIMEOUT_SEC,
                                                             MATTER_AWS_NWP_DNS_RETRY_COUNT, SL_NET_DNS_TYPE_IPV4, outIp);
    if (status != SL_STATUS_OK)
    {
        ChipLogError(DeviceLayer, "[MatterAws NWP] DNS resolve failed for %s: 0x%lx", hostname,
                     static_cast<unsigned long>(status));
        return SL_NETWORK_TCP_ERR_SOCKET_CONNECT;
    }

    ChipLogProgress(DeviceLayer, "[MatterAws NWP] resolved %s -> %u.%u.%u.%u", hostname, outIp->ip.v4.bytes[0],
                    outIp->ip.v4.bytes[1], outIp->ip.v4.bytes[2], outIp->ip.v4.bytes[3]);
    return SL_NETWORK_SUCCESS;
}

int SetTlsSni(int sock, const char * host, size_t hostLen)
{
    if (sock < 0 || host == nullptr || hostLen == 0 || hostLen > MATTER_AWS_NWP_MAX_HOSTNAME_LEN)
    {
        return -1;
    }

    uint8_t storage[sizeof(sl_si91x_socket_type_length_value_t) + MATTER_AWS_NWP_MAX_HOSTNAME_LEN];
    auto * tlv = reinterpret_cast<sl_si91x_socket_type_length_value_t *>(storage);
    tlv->type   = SL_SI91X_TLS_EXTENSION_SNI_TYPE;
    tlv->length = static_cast<uint16_t>(hostLen);
    memcpy(tlv->value, host, hostLen);

    const socklen_t optLen = static_cast<socklen_t>(sizeof(sl_si91x_socket_type_length_value_t) + hostLen);
    return sl_si91x_setsockopt(sock, SL_SI91X_SOL_SOCKET, SL_SI91X_SO_TLS_SNI, tlv, optLen);
}

int NwpTcpConnect(Network * network, const sl_ip_address_t * ip, const char * host, size_t hostLen, uint16_t dst_port,
                  uint16_t src_port, bool ssl)
{
    if (network == nullptr || ip == nullptr || ip->type != SL_IPV4)
    {
        return SL_NETWORK_ERR_INVALID_FLAGS;
    }

    if (network->socket >= 0)
    {
        NetworkDisconnect(network);
    }

    network->socket = sl_si91x_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (network->socket < 0)
    {
        ChipLogError(DeviceLayer, "[MatterAws NWP] sl_si91x_socket failed errno=%d", errno);
        return SL_NETWORK_TCP_ERR_SOCKET_CREATE;
    }

    if (ssl)
    {
        if (!sTlsConfigured)
        {
            ChipLogError(DeviceLayer, "[MatterAws NWP] TLS requested but SSLConfigure was not completed");
            NetworkDisconnect(network);
            return SL_NETWORK_TCP_ERR_SETSOCKOPT;
        }

        uint32_t ssl_v12 = SL_SI91X_ENABLE_TLS | SL_SI91X_TLS_V_1_2;
        if (sl_si91x_setsockopt(network->socket, SL_SI91X_SOL_SOCKET, SL_SI91X_SO_SSL_V_1_2_ENABLE, &ssl_v12,
                                sizeof(ssl_v12)) < 0)
        {
            ChipLogError(DeviceLayer, "[MatterAws NWP] SO_SSL_V_1_2_ENABLE failed errno=%d", errno);
            NetworkDisconnect(network);
            return SL_NETWORK_TCP_ERR_SETSOCKOPT;
        }

        if (sl_si91x_setsockopt(network->socket, SL_SI91X_SOL_SOCKET, SL_SI91X_SO_CERT_INDEX, &sCertIndex,
                                sizeof(sCertIndex)) < 0)
        {
            ChipLogError(DeviceLayer, "[MatterAws NWP] SO_CERT_INDEX failed errno=%d", errno);
            NetworkDisconnect(network);
            return SL_NETWORK_TCP_ERR_SETSOCKOPT;
        }

        // AWS IoT ATS endpoints require SNI (same as wiseconnect AWS SDK wrapper).
        if (SetTlsSni(network->socket, host, hostLen) < 0)
        {
            ChipLogError(DeviceLayer, "[MatterAws NWP] SO_TLS_SNI failed errno=%d", errno);
            NetworkDisconnect(network);
            return SL_NETWORK_TCP_ERR_SETSOCKOPT;
        }

        ChipLogProgress(DeviceLayer, "[MatterAws NWP] TLS enabled cert_idx=%u sni_len=%u",
                        static_cast<unsigned>(sCertIndex), static_cast<unsigned>(hostLen));
    }

    sockaddr_in client_address = {};
    client_address.sin_family  = AF_INET;
    client_address.sin_port    = src_port;

    if (sl_si91x_bind(network->socket, reinterpret_cast<sockaddr *>(&client_address), sizeof(client_address)) != 0)
    {
        ChipLogError(DeviceLayer, "[MatterAws NWP] bind failed errno=%d", errno);
        NetworkDisconnect(network);
        return SL_NETWORK_TCP_ERR_SOCKET_BIND;
    }

    sockaddr_in server_address = {};
    server_address.sin_family  = AF_INET;
    server_address.sin_port    = dst_port;
    memcpy(&server_address.sin_addr.s_addr, ip->ip.v4.bytes, sizeof(server_address.sin_addr.s_addr));

    ChipLogProgress(DeviceLayer, "[MatterAws NWP] connecting %u.%u.%u.%u:%u ssl=%d", ip->ip.v4.bytes[0], ip->ip.v4.bytes[1],
                    ip->ip.v4.bytes[2], ip->ip.v4.bytes[3], dst_port, ssl ? 1 : 0);

    if (sl_si91x_connect(network->socket, reinterpret_cast<sockaddr *>(&server_address), sizeof(server_address)) < 0)
    {
        ChipLogError(DeviceLayer, "[MatterAws NWP] connect failed errno=%d", errno);
        NetworkDisconnect(network);
        return SL_NETWORK_TCP_ERR_SOCKET_CONNECT;
    }

    /* Prefer idle-timeout read semantics used by sl_paho_network_connect. */
    network->mqttread = MatterAwsNwpMqttRead;

    ChipLogProgress(DeviceLayer, "[MatterAws NWP] TCP/TLS connect ok sock=%d", network->socket);
    return SL_NETWORK_SUCCESS;
}

} // namespace

extern "C" int MatterAwsNwp_NetworkInit(Network * network)
{
    if (network == nullptr)
    {
        return SL_NETWORK_ERR_NULL_STRUCTURE;
    }

    NetworkInit(network);
    return SL_NETWORK_SUCCESS;
}

extern "C" int MatterAwsNwp_SSLConfigure(const uint8_t * ca, size_t ca_len, const uint8_t * privkey, size_t privkey_len,
                                         const uint8_t * privkey_pass, size_t privkey_pass_len, const uint8_t * cert,
                                         size_t cert_len)
{
    (void) privkey_pass;
    (void) privkey_pass_len;

    sTlsConfigured = false;
    sCertIndex     = MATTER_AWS_NWP_CERT_INDEX;

    if (ca == nullptr || ca_len <= 1 || cert == nullptr || cert_len <= 1 || privkey == nullptr || privkey_len <= 1)
    {
        ChipLogDetail(DeviceLayer, "[MatterAws NWP] SSLConfigure skipped (incomplete PEM args)");
        return SL_NETWORK_ERR_NULL_ADDRESS;
    }

    sl_status_t st = sl_net_set_credential(static_cast<sl_net_credential_id_t>(SL_NET_TLS_SERVER_CREDENTIAL_ID(sCertIndex)),
                                           SL_NET_SIGNING_CERTIFICATE, ca, static_cast<uint32_t>(ca_len));
    if (st != SL_STATUS_OK)
    {
        ChipLogError(DeviceLayer, "[MatterAws NWP] CA credential failed 0x%lx", static_cast<unsigned long>(st));
        return SL_NETWORK_TCP_ERR_SETSOCKOPT;
    }

    st = sl_net_set_credential(static_cast<sl_net_credential_id_t>(SL_NET_TLS_CLIENT_CREDENTIAL_ID(sCertIndex)),
                               SL_NET_CERTIFICATE, cert, static_cast<uint32_t>(cert_len));
    if (st != SL_STATUS_OK)
    {
        ChipLogError(DeviceLayer, "[MatterAws NWP] device cert failed 0x%lx", static_cast<unsigned long>(st));
        return SL_NETWORK_TCP_ERR_SETSOCKOPT;
    }

    st = sl_net_set_credential(static_cast<sl_net_credential_id_t>(SL_NET_TLS_CLIENT_CREDENTIAL_ID(sCertIndex)),
                               SL_NET_PRIVATE_KEY, privkey, static_cast<uint32_t>(privkey_len));
    if (st != SL_STATUS_OK)
    {
        ChipLogError(DeviceLayer, "[MatterAws NWP] private key failed 0x%lx", static_cast<unsigned long>(st));
        return SL_NETWORK_TCP_ERR_SETSOCKOPT;
    }

    sTlsConfigured = true;
    ChipLogDetail(DeviceLayer, "[MatterAws NWP] SSL credentials loaded cert_idx=%u", static_cast<unsigned>(sCertIndex));
    return SL_NETWORK_SUCCESS;
}

extern "C" int MatterAwsNwp_NetworkConnect(Network * network, const char * host, size_t hostLen, uint16_t dst_port,
                                           uint16_t src_port, bool ssl)
{
    if (network == nullptr)
    {
        return SL_NETWORK_ERR_NULL_STRUCTURE;
    }
    if (host == nullptr)
    {
        return SL_NETWORK_ERR_NULL_ADDRESS;
    }
    if (network->transport_type != MQTT_TRANSPORT_TCP)
    {
        return SL_NETWORK_ERR_INVALID_TYPE;
    }

    sl_ip_address_t ip = {};
    const int dnsRc    = ResolveBrokerIpv4(host, hostLen, &ip);
    if (dnsRc != SL_NETWORK_SUCCESS)
    {
        return dnsRc;
    }

    return NwpTcpConnect(network, &ip, host, hostLen, dst_port, src_port, ssl);
}

extern "C" void MatterAwsNwp_NetworkDisconnect(Network * network)
{
    if (network == nullptr)
    {
        return;
    }
    NetworkDisconnect(network);
}
