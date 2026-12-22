/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm Generic Packet Router (GPR) over ADSP GLINK "adsp_apps". */
#ifndef HOUJI_GPR_H
#define HOUJI_GPR_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define GPR_VERSION              0u
#define GPR_HEADER_BYTES         24u
#define GPR_MAX_PACKET           512u
#define GPR_DOMAIN_ADSP          2u
#define GPR_DOMAIN_APPS          3u
#define GPR_PORT_APM             1u
#define GPR_OP_BASIC_RESULT      0x02001005u
#define GPR_OP_APM_GET_SPF_STATE 0x01001021u
#define GPR_OP_APM_SPF_STATE     0x02001007u

enum {
    GprOk = 0,
    GprShort = -1,
    GprBadVersion = -2,
    GprBadHeader = -3,
    GprBadSize = -4,
};

typedef struct {
    uint32_t version, header_bytes, size;
    uint32_t dst_domain, src_domain, src_port, dst_port, token, opcode;
    const uint8_t *payload;
    uint32_t payload_bytes;
} GprPacket;

uint32_t gpr_encode(uint8_t *out, uint32_t capacity, const GprPacket *p, const void *payload, uint32_t payload_bytes);
int      gpr_decode(const uint8_t *in, uint32_t length, GprPacket *p);
int      gpr_basic_result(const GprPacket *p, uint32_t *opcode, uint32_t *status);

#ifdef __cplusplus
}
#endif
#endif
