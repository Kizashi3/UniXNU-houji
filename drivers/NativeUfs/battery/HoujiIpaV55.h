/* SPDX-License-Identifier: BSD-2-Clause */
/* SM8650 (Lanai) IPA v5.5 / GSI v5.0 / QMAPv5 data-path engine for Xiaomi 14 (houji). */
#ifndef HOUJI_IPA_V55_H
#define HOUJI_IPA_V55_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*HoujiIpaQmiSendFn)(void *ctx, int is_client, uint32_t node, uint32_t port,
                                 const void *data, uint32_t length);
typedef void (*HoujiIpaRxFn)(uint32_t mux_id, const uint8_t *ip, uint32_t length, uint32_t ip_version);

/* SM8650 IPA v5.5 endpoint IDs (Linux drivers/net/ipa/data/ipa_data-v5.5.c). */
#define HOUJI_IPA_EP_AP_MODEM_TX   2u
#define HOUJI_IPA_EP_MODEM_AP_TX   12u
#define HOUJI_IPA_EP_AP_COMMAND_TX 14u
#define HOUJI_IPA_EP_MODEM_NLO_TX  15u
#define HOUJI_IPA_EP_AP_LAN_RX     17u
#define HOUJI_IPA_EP_MODEM_AP_RX   22u
#define HOUJI_IPA_EP_AP_MODEM_RX   24u

/* IPA QMI service ID and QRTR instances. */
#define HOUJI_IPA_QMI_SERVICE        0x31u
#define HOUJI_IPA_QMI_HOST_INSTANCE  0x0101u /* version=1, instance=1 */
#define HOUJI_IPA_QMI_MODEM_INSTANCE 0x0201u /* version=1, instance=2 */

/* Step 1 (before IPA PAS 15 firmware load): configure APPS SMMU 0x4a0/0x4a2 + IPA hardware/SRAM/resources. */
int houji_ipa_prepare_smmu(HoujiIpaQmiSendFn send_fn, void *send_ctx);

/* Step 1b (after IPA clock/BCM votes, BEFORE PAS 15 auth_reset, matching Linux ipa_probe): */
int houji_ipa_config(void);

/* Step 2 (immediately after PAS 15 ipa_fws auth_reset, before MPSS boot): setup GSI v5.0, endpoints,
 * immediate-command SRAM/table init, and LAN_RX default route. */
int houji_ipa_config_and_setup(void);

/* Step 3 (after MPSS QRTR is up): IPA QMI handshake & data-channel open. */
void houji_ipa_on_modem_server(uint32_t node, uint32_t port);
void houji_ipa_on_qmi(int is_client, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length);

/* Data plane (called on the serialized MPSS/QRTR worker thread). */
void houji_ipa_set_rx_callback(HoujiIpaRxFn cb);
void houji_ipa_set_qmap_version(uint32_t qmap_ver); /* 5 = QMAPv5 (default), 4 = QMAPv4, 1 = plain QMAP */
int  houji_ipa_is_ready(void);
int  houji_ipa_send_ip(uint32_t mux_id, const uint8_t *ip, uint32_t length);
void houji_ipa_poll(void);
void houji_ipa_report(void);

#ifdef __cplusplus
}
#endif

#endif /* HOUJI_IPA_V55_H */
