/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CELLULAR_MAV10_QMI_H
#define CELLULAR_MAV10_QMI_H

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

struct mav10_qmi_ctx {
	int fd;
	uint8_t ctl_txid;
	uint16_t svc_txid;
	int bsp_state_valid;
	uint32_t bsp_state;
};

struct mav10_net_cfg {
	uint32_t handle;
	struct in_addr ip;
	struct in_addr mask;
	struct in_addr gw;
	struct in_addr dns1;
	struct in_addr dns2;
	uint32_t mtu;
};

int qmi_open(struct mav10_qmi_ctx *ctx, const char *cdc_wdm_path);
void qmi_close(struct mav10_qmi_ctx *ctx);

int mav10_qmi_activate(struct mav10_qmi_ctx *ctx, const uint8_t *ticket, size_t ticket_len, int mav13);
int mav10_qmi_status(struct mav10_qmi_ctx *ctx, int ensure_online, int *registered_out);
int mav10_qmi_data_up(struct mav10_qmi_ctx *ctx, const char *apn,
		      const char *user, const char *pass,
		      uint8_t mux_id, int mav13, struct mav10_net_cfg *cfg_out);
int mav10_qmi_send_sms(struct mav10_qmi_ctx *ctx, const char *to, const char *text);
int mav10_selftest_qmi(void);

#endif
