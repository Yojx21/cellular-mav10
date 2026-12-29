/* SPDX-License-Identifier: GPL-2.0-only */
#include "qmi.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define QMI_SVC_CTL 0x00U
#define QMI_SVC_WDS 0x01U
#define QMI_SVC_DMS 0x02U
#define QMI_SVC_NAS 0x03U
#define QMI_SVC_WMS 0x05U
#define QMI_SVC_BSP 0xE2U

static inline uint16_t q_rd16(const uint8_t *p)
{
	uint16_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint32_t q_rd32(const uint8_t *p)
{
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void q_wr16(uint8_t *p, uint16_t v)
{
	memcpy(p, &v, sizeof(v));
}

static inline void q_wr32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static double q_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

struct tlv_buf {
	uint8_t data[2048];
	size_t len;
};

static int tlv_add(struct tlv_buf *b, uint8_t type, const void *val, uint16_t vlen)
{
	if (b->len + 3U + vlen > sizeof(b->data))
		return -ENOMEM;
	b->data[b->len++] = type;
	q_wr16(b->data + b->len, vlen);
	b->len += 2;
	if (vlen > 0 && val)
		memcpy(b->data + b->len, val, vlen);
	b->len += vlen;
	return 0;
}

static int tlv_add_u8(struct tlv_buf *b, uint8_t type, uint8_t v)
{
	return tlv_add(b, type, &v, 1);
}

static int tlv_add_u16(struct tlv_buf *b, uint8_t type, uint16_t v)
{
	uint8_t raw[2];
	q_wr16(raw, v);
	return tlv_add(b, type, raw, 2);
}

static int tlv_add_u32(struct tlv_buf *b, uint8_t type, uint32_t v)
{
	uint8_t raw[4];
	q_wr32(raw, v);
	return tlv_add(b, type, raw, 4);
}

static const uint8_t *tlv_find(const uint8_t *tlvs, size_t len, uint8_t type, uint16_t *vlen_out)
{
	size_t off = 0;
	while (off + 3 <= len) {
		uint8_t t = tlvs[off];
		uint16_t l = q_rd16(tlvs + off + 1);
		if (off + 3 + l > len)
			break;
		if (t == type) {
			*vlen_out = l;
			return tlvs + off + 3;
		}
		off += 3U + l;
	}
	return NULL;
}

static int qmi_result_code(const uint8_t *tlvs, size_t len, uint16_t *err_out)
{
	uint16_t l = 0;
	const uint8_t *v = tlv_find(tlvs, len, 0x02U, &l);
	if (!v || l < 4)
		return 0;
	uint16_t res = q_rd16(v);
	uint16_t err = q_rd16(v + 2);
	if (err_out)
		*err_out = err;
	return res == 0 ? 0 : -1;
}

static int qmi_bsp_state_from_tlvs(const uint8_t *tlvs, size_t len, uint32_t *state_out)
{
	uint16_t l = 0;
	const uint8_t *v = tlv_find(tlvs, len, 0x01U, &l);
	if (!v || l < 1)
		return -ENOENT;
	*state_out = v[0];
	return 0;
}

int qmi_open(struct mav10_qmi_ctx *ctx, const char *cdc_wdm_path)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->fd = open(cdc_wdm_path, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (ctx->fd < 0)
		return -errno;
	ctx->ctl_txid = 1;
	ctx->svc_txid = 1;
	return 0;
}

void qmi_close(struct mav10_qmi_ctx *ctx)
{
	if (ctx->fd >= 0)
		close(ctx->fd);
	ctx->fd = -1;
}

static int qmi_write_pkt(struct mav10_qmi_ctx *ctx, const uint8_t *pkt, size_t len, int timeout_ms)
{
	double dl = q_now() + (double)timeout_ms / 1000.0;
	while (1) {
		ssize_t w = write(ctx->fd, pkt, len);
		if (w == (ssize_t)len)
			return 0;
		if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
			return -errno;
		int rem = (int)((dl - q_now()) * 1000.0);
		if (rem <= 0)
			return -ETIMEDOUT;
		struct pollfd pfd = { .fd = ctx->fd, .events = POLLOUT };
		int pr = poll(&pfd, 1, rem);
		if (pr < 0 && errno != EINTR)
			return -errno;
		if (pr == 0)
			return -ETIMEDOUT;
	}
}

static int qmi_read_pkt(struct mav10_qmi_ctx *ctx, uint8_t *buf, size_t cap, int timeout_ms)
{
	double dl = q_now() + (double)timeout_ms / 1000.0;
	while (1) {
		int rem = (int)((dl - q_now()) * 1000.0);
		if (rem <= 0)
			return -ETIMEDOUT;
		struct pollfd pfd = { .fd = ctx->fd, .events = POLLIN | POLLERR | POLLHUP };
		int pr = poll(&pfd, 1, rem);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (pr == 0)
			return -ETIMEDOUT;
		ssize_t r = read(ctx->fd, buf, cap);
		if (r > 0)
			return (int)r;
		if (r == 0)
			return -EPIPE;
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			continue;
		return -errno;
	}
}

static int qmi_txn(struct mav10_qmi_ctx *ctx, uint8_t svc, uint8_t cid,
		   uint16_t msg_id, const struct tlv_buf *req,
		   uint8_t *resp_tlvs, size_t resp_cap, size_t *resp_len,
		   uint16_t *qmi_err, int timeout_ms)
{
	uint8_t pkt[2100];
	size_t req_tlen = req ? req->len : 0;
	size_t total;
	uint16_t txid;

	if (qmi_err)
		*qmi_err = 0;
	if (svc == QMI_SVC_CTL) {
		if (12U + req_tlen > sizeof(pkt))
			return -EMSGSIZE;
		txid = ctx->ctl_txid++;
		if (ctx->ctl_txid == 0)
			ctx->ctl_txid = 1;
		pkt[0] = 0x01;
		q_wr16(pkt + 1, (uint16_t)(11U + req_tlen));
		pkt[3] = 0x00;
		pkt[4] = QMI_SVC_CTL;
		pkt[5] = 0x00;
		pkt[6] = 0x00;
		pkt[7] = (uint8_t)txid;
		q_wr16(pkt + 8, msg_id);
		q_wr16(pkt + 10, (uint16_t)req_tlen);
		if (req_tlen)
			memcpy(pkt + 12, req->data, req_tlen);
		total = 12U + req_tlen;
	} else {
		if (13U + req_tlen > sizeof(pkt))
			return -EMSGSIZE;
		txid = ctx->svc_txid++;
		if (ctx->svc_txid == 0)
			ctx->svc_txid = 1;
		pkt[0] = 0x01;
		q_wr16(pkt + 1, (uint16_t)(12U + req_tlen));
		pkt[3] = 0x00;
		pkt[4] = svc;
		pkt[5] = cid;
		pkt[6] = 0x00;
		q_wr16(pkt + 7, txid);
		q_wr16(pkt + 9, msg_id);
		q_wr16(pkt + 11, (uint16_t)req_tlen);
		if (req_tlen)
			memcpy(pkt + 13, req->data, req_tlen);
		total = 13U + req_tlen;
	}

	int rc = qmi_write_pkt(ctx, pkt, total, 5000);
	if (rc < 0)
		return rc;

	double dl = q_now() + (double)timeout_ms / 1000.0;
	while (1) {
		int rem = (int)((dl - q_now()) * 1000.0);
		if (rem <= 0)
			return -ETIMEDOUT;
		uint8_t rx[2100];
		int n = qmi_read_pkt(ctx, rx, sizeof(rx), rem);
		if (n < 0)
			return n;
		if (n < 12 || rx[0] != 0x01)
			continue;
		if (rx[4] != svc)
			continue;
		if (svc == QMI_SVC_BSP && rx[6] == 0x04) {
			/* Keep a 0xB00C activation state indication that arrives while
			 * waiting for another response (e.g. 0xB00D). */
			if (n >= 13 && rx[5] == cid && q_rd16(rx + 9) == 0xB00C) {
				uint16_t tlen = q_rd16(rx + 11);
				uint32_t state;
				if ((size_t)n >= 13U + tlen &&
				    qmi_bsp_state_from_tlvs(rx + 13, tlen, &state) == 0) {
					ctx->bsp_state = state;
					ctx->bsp_state_valid = 1;
				}
			}
			continue;
		}
		if (svc == QMI_SVC_CTL) {
			if (rx[5] != 0x00 || rx[6] != 0x01 || rx[7] != (uint8_t)txid)
				continue;
			uint16_t r_msg = q_rd16(rx + 8);
			uint16_t r_tlen = q_rd16(rx + 10);
			if (r_msg != msg_id || (size_t)n < 12U + r_tlen)
				continue;
			size_t copy = r_tlen < resp_cap ? r_tlen : resp_cap;
			if (resp_tlvs && copy)
				memcpy(resp_tlvs, rx + 12, copy);
			if (resp_len)
				*resp_len = copy;
			return qmi_result_code(rx + 12, r_tlen, qmi_err);
		} else {
			if (n < 13 || rx[5] != cid || rx[6] != 0x02)
				continue;
			uint16_t r_tx = q_rd16(rx + 7);
			uint16_t r_msg = q_rd16(rx + 9);
			uint16_t r_tlen = q_rd16(rx + 11);
			if (r_tx != txid || r_msg != msg_id || (size_t)n < 13U + r_tlen)
				continue;
			size_t copy = r_tlen < resp_cap ? r_tlen : resp_cap;
			if (resp_tlvs && copy)
				memcpy(resp_tlvs, rx + 13, copy);
			if (resp_len)
				*resp_len = copy;
			return qmi_result_code(rx + 13, r_tlen, qmi_err);
		}
	}
}

static int qmi_alloc_cid(struct mav10_qmi_ctx *ctx, uint8_t svc, uint8_t *cid_out)
{
	struct tlv_buf req = {0};
	uint8_t tlvs[256];
	size_t rlen = 0;
	uint16_t qerr = 0;

	tlv_add_u8(&req, 0x01, svc);
	int rc = qmi_txn(ctx, QMI_SVC_CTL, 0, 0x0022, &req, tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
	if (rc != 0) {
		fprintf(stderr, "[qmi] CTL alloc_cid(0x%02x) failed rc=%d qmi_err=0x%x\n", svc, rc, qerr);
		return rc < 0 ? rc : -EIO;
	}
	uint16_t vl = 0;
	const uint8_t *v = tlv_find(tlvs, rlen, 0x01, &vl);
	if (!v || vl < 2 || v[0] != svc)
		return -EPROTO;
	*cid_out = v[1];
	return 0;
}

static void qmi_release_cid(struct mav10_qmi_ctx *ctx, uint8_t svc, uint8_t cid)
{
	struct tlv_buf req = {0};
	uint8_t pair[2] = { svc, cid };
	tlv_add(&req, 0x01, pair, 2);
	qmi_txn(ctx, QMI_SVC_CTL, 0, 0x0023, &req, NULL, 0, NULL, NULL, 2000);
}

static int qmi_bsp_wait_state(struct mav10_qmi_ctx *ctx, uint8_t cid, int timeout_ms,
			      uint32_t *state_out)
{
	if (ctx->bsp_state_valid) {
		*state_out = ctx->bsp_state;
		ctx->bsp_state_valid = 0;
		return 0;
	}
	double dl = q_now() + (double)timeout_ms / 1000.0;

	while (1) {
		int rem = (int)((dl - q_now()) * 1000.0);
		if (rem <= 0)
			return -ETIMEDOUT;
		uint8_t rx[2100];
		int n = qmi_read_pkt(ctx, rx, sizeof(rx), rem);
		if (n < 0)
			return n;
		if (n < 13 || rx[0] != 0x01 || rx[4] != QMI_SVC_BSP ||
		    rx[5] != cid || rx[6] != 0x04 || q_rd16(rx + 9) != 0xB00C)
			continue;
		uint16_t tlen = q_rd16(rx + 11);
		if ((size_t)n < 13U + tlen)
			continue;
		uint32_t state;
		if (qmi_bsp_state_from_tlvs(rx + 13, tlen, &state) == 0) {
			*state_out = state;
			return 0;
		}
	}
}

int mav10_qmi_activate(struct mav10_qmi_ctx *ctx, const uint8_t *ticket, size_t ticket_len,
		       int mav13)
{
	uint8_t bsp_cid = 0;
	uint8_t tlvs[1024];
	size_t rlen = 0;
	uint16_t qerr = 0;
	uint16_t vl = 0;
	const uint8_t *v;
	int rc;

	if ((rc = qmi_alloc_cid(ctx, QMI_SVC_BSP, &bsp_cid)) < 0)
		return rc;

	if (mav13) {
		struct tlv_buf req = {0};
		uint32_t state = 0;

		ctx->bsp_state_valid = 0;
		if (tlv_add_u8(&req, 0x01, 1) < 0) {
			qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
			return -EINVAL;
		}
		rc = qmi_txn(ctx, QMI_SVC_BSP, bsp_cid, 0xB00C, &req,
			     tlvs, sizeof(tlvs), &rlen, &qerr, 3000);
		if (rc != 0) {
			fprintf(stderr, "[bsp] 0xB00C ActivationRegister failed rc=%d qmi_err=0x%x\n",
				rc, qerr);
			qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
			return -EACCES;
		}
		int have_state = qmi_bsp_state_from_tlvs(tlvs, rlen, &state) == 0;
		if (!have_state && ctx->bsp_state_valid) {
			state = ctx->bsp_state;
			have_state = 1;
		}
		if (have_state)
			printf("[bsp] ActivationRegister (0xB00C) accepted; state=%u%s\n",
			       state, state == 0 ? " (activated)" : "");
		else
			printf("[bsp] ActivationRegister (0xB00C) accepted\n");

		if (have_state && state == 0) {
			printf("[bsp] already activated; skipping 0xB00D\n");
		} else if (ticket && ticket_len > 0) {
			ctx->bsp_state_valid = 0;
			req.len = 0;
			if (tlv_add(&req, 0x01, ticket, (uint16_t)ticket_len) < 0) {
				qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
				return -EINVAL;
			}
			rc = qmi_txn(ctx, QMI_SVC_BSP, bsp_cid, 0xB00D, &req,
				     tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
			if (rc != 0) {
				fprintf(stderr, "[bsp] 0xB00D ActivationSetTicket failed rc=%d qmi_err=0x%x\n",
					rc, qerr);
				qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
				return -EACCES;
			}
			printf("[bsp] 0xB00D set activation ticket (%zu B) accepted\n", ticket_len);
			rc = qmi_bsp_wait_state(ctx, bsp_cid, 3000, &state);
			if (rc != 0) {
				fprintf(stderr, "[bsp] activation state wait failed rc=%d\n", rc);
				qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
				return -EACCES;
			}
			if (state != 0) {
				fprintf(stderr, "[bsp] activation state=%u (not activated)\n", state);
				qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
				return -EACCES;
			}
			printf("[bsp] activation state=0 (activated)\n");
		} else {
			printf("[bsp] no activation ticket supplied; continuing without 0xB00D\n");
		}
	} else {
		/* Mirror CommCenter Mav10 BSP query order before checking/sending ticket */
		(void)qmi_txn(ctx, QMI_SVC_BSP, bsp_cid, 0xB008, NULL, NULL, 0, NULL, NULL, 3000);
		(void)qmi_txn(ctx, QMI_SVC_BSP, bsp_cid, 0xB001, NULL, NULL, 0, NULL, NULL, 3000);
		(void)qmi_txn(ctx, QMI_SVC_BSP, bsp_cid, 0xB004, NULL, NULL, 0, NULL, NULL, 3000);

		uint32_t state = 0xFFFFFFFFU;
		rc = qmi_txn(ctx, QMI_SVC_BSP, bsp_cid, 0xB003, NULL, tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
		if (rc == 0) {
			v = tlv_find(tlvs, rlen, 0x03, &vl);
			if (v && vl >= 4)
				state = q_rd32(v);
		}
		printf("[bsp] initial activation state=0x%x\n", state);

		if (state != 0) {
			if (!ticket || ticket_len == 0) {
				printf("[bsp] modem unactivated (state=0x%x) and no ticket supplied; continuing without 0xB002 activation\n", state);
			} else {
				struct tlv_buf req = {0};
				if (tlv_add(&req, 0x01, ticket, (uint16_t)ticket_len) < 0) {
					qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
					return -EINVAL;
				}
				rc = qmi_txn(ctx, QMI_SVC_BSP, bsp_cid, 0xB002, &req, tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
				if (rc != 0) {
					fprintf(stderr, "[bsp] 0xB002 activation failed rc=%d qmi_err=0x%x\n", rc, qerr);
					qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
					return -EACCES;
				}
				uint32_t new_state = 0xFFFFFFFFU;
				v = tlv_find(tlvs, rlen, 0x03, &vl);
				if (v && vl >= 4)
					new_state = q_rd32(v);
				printf("[bsp] 0xB002 send activation manifest -> state=0x%x\n", new_state);
				if (new_state != 0) {
					qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
					return -EACCES;
				}
			}
		}
	}

	uint8_t cal1 = 0, cal2 = 0;
	if (qmi_txn(ctx, QMI_SVC_BSP, bsp_cid, 0xE009, NULL, tlvs, sizeof(tlvs), &rlen, NULL, 3000) == 0) {
		v = tlv_find(tlvs, rlen, 0x01, &vl);
		if (v && vl >= 1) cal1 = v[0];
	}
	if (qmi_txn(ctx, QMI_SVC_BSP, bsp_cid, 0xE018, NULL, tlvs, sizeof(tlvs), &rlen, NULL, 3000) == 0) {
		v = tlv_find(tlvs, rlen, 0x01, &vl);
		if (v && vl >= 1) cal2 = v[0];
	}
	printf("[bsp] RF calibration flags: 0xE009=%u 0xE018=%u\n", cal1, cal2);

	qmi_release_cid(ctx, QMI_SVC_BSP, bsp_cid);
	return 0;
}

/*
 * NAS Get Serving System (0x0024) TLV 0x01:
 *   v[0]=registration_state, v[1]=cs_attach_state, v[2]=ps_attach_state,
 *   v[3]=selected_network, v[4]=radio_if_len, v[5..]=radio_if[].
 */
static int parse_nas_serving_system(const uint8_t *v, uint16_t vl,
				    uint8_t *reg, uint8_t *cs, uint8_t *ps, uint8_t *rat)
{
	if (!v || vl < 5)
		return -1;
	*reg = v[0];
	*cs = v[1];
	*ps = v[2];
	uint8_t nrat = v[4];
	*rat = (nrat > 0 && vl >= 6) ? v[5] : 0;
	return 0;
}

int mav10_qmi_status(struct mav10_qmi_ctx *ctx, int ensure_online, int *registered_out)
{
	uint8_t dms_cid = 0, nas_cid = 0;
	uint8_t tlvs[512];
	size_t rlen = 0;
	uint16_t qerr = 0, vl = 0;
	const uint8_t *v;
	int rc;

	if (registered_out)
		*registered_out = 0;

	if ((rc = qmi_alloc_cid(ctx, QMI_SVC_DMS, &dms_cid)) < 0)
		return rc;
	rc = qmi_txn(ctx, QMI_SVC_DMS, dms_cid, 0x002D, NULL, tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
	uint8_t op_mode = 0xFF;
	if (rc == 0 && (v = tlv_find(tlvs, rlen, 0x01, &vl)) != NULL && vl >= 1)
		op_mode = v[0];
	printf("[dms] operating_mode=%u\n", op_mode);

	if (ensure_online && op_mode != 0) {
		struct tlv_buf req = {0};
		tlv_add_u8(&req, 0x01, 0);
		rc = qmi_txn(ctx, QMI_SVC_DMS, dms_cid, 0x002E, &req, tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
		if (rc != 0) {
			fprintf(stderr, "[dms] Set Operating Mode online failed rc=%d qmi_err=0x%x\n", rc, qerr);
			qmi_release_cid(ctx, QMI_SVC_DMS, dms_cid);
			return -EIO;
		}
		printf("[dms] set operating_mode=0 (online)\n");
	}
	qmi_release_cid(ctx, QMI_SVC_DMS, dms_cid);

	if ((rc = qmi_alloc_cid(ctx, QMI_SVC_NAS, &nas_cid)) < 0)
		return rc;
	rc = qmi_txn(ctx, QMI_SVC_NAS, nas_cid, 0x0024, NULL, tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
	if (rc == 0 && (v = tlv_find(tlvs, rlen, 0x01, &vl)) != NULL && vl >= 5) {
		uint8_t reg = 0, cs = 0, ps = 0, rat = 0;
		(void)parse_nas_serving_system(v, vl, &reg, &cs, &ps, &rat);
		uint16_t mcc = 0, mnc = 0;
		const uint8_t *plmn = tlv_find(tlvs, rlen, 0x12, &vl);
		if (plmn && vl >= 4) {
			mcc = q_rd16(plmn);
			mnc = q_rd16(plmn + 2);
		}
		printf("[nas] reg=%u cs=%u ps=%u rat=%u plmn=%u/%u\n",
		       reg, cs, ps, rat, mcc, mnc);
		if (registered_out && reg == 1)
			*registered_out = 1;
	} else {
		printf("[nas] get_serving_system rc=%d qmi_err=0x%x\n", rc, qerr);
	}
	qmi_release_cid(ctx, QMI_SVC_NAS, nas_cid);
	return 0;
}

int mav10_qmi_data_up(struct mav10_qmi_ctx *ctx, const char *apn,
		      const char *user, const char *pass,
		      uint8_t mux_id, int mav13, struct mav10_net_cfg *cfg_out)
{
	uint8_t wds_cid = 0;
	uint8_t tlvs[1024];
	size_t rlen = 0;
	uint16_t qerr = 0, vl = 0;
	const uint8_t *v;
	int rc;

	memset(cfg_out, 0, sizeof(*cfg_out));

	/* Configure QMAP + Raw IP over CTL Set Data Format (0x0026) */
	struct tlv_buf ctl_req = {0};
	tlv_add_u8(&ctl_req, 0x01, 0x00);      /* QoS header off */
	tlv_add_u16(&ctl_req, 0x10, 0x0002);   /* Raw IP */
	tlv_add_u8(&ctl_req, 0x11, 0x05);      /* QMAP */
	rc = qmi_txn(ctx, QMI_SVC_CTL, 0, 0x0026, &ctl_req, tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
	if (rc != 0) {
		fprintf(stderr, "[ctl] Set Data Format failed rc=%d qmi_err=0x%x\n", rc, qerr);
		return -EIO;
	}

	if ((rc = qmi_alloc_cid(ctx, QMI_SVC_WDS, &wds_cid)) < 0)
		return rc;

	if (mav13) {
		/* Bind the mux to the modem's PCIe data port (Mav13 over MHI). */
		struct tlv_buf bind_req = {0};
		uint8_t ep[8];
		q_wr32(ep, 3);     /* PCIe endpoint */
		q_wr32(ep + 4, 4); /* interface number */
		tlv_add(&bind_req, 0x10, ep, sizeof(ep));
		tlv_add_u8(&bind_req, 0x11, mux_id);
		rc = qmi_txn(ctx, QMI_SVC_WDS, wds_cid, 0x00A2, &bind_req, tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
		printf("[wds] bind_mux_data_port rc=%d err=0x%x mux_id=%u\n", rc, qerr, mux_id);
		if (rc != 0) {
			qmi_release_cid(ctx, QMI_SVC_WDS, wds_cid);
			return -EIO;
		}
	}

	struct tlv_buf start_req = {0};
	if (apn && *apn)
		tlv_add(&start_req, 0x14, apn, (uint16_t)strlen(apn));
	if (user && *user) {
		tlv_add_u8(&start_req, 0x16, 3); /* PAP or CHAP */
		tlv_add(&start_req, 0x17, user, (uint16_t)strlen(user));
		if (pass && *pass)
			tlv_add(&start_req, 0x18, pass, (uint16_t)strlen(pass));
	}
	tlv_add_u8(&start_req, 0x19, 4); /* IPv4 */

	rc = qmi_txn(ctx, QMI_SVC_WDS, wds_cid, 0x0020, &start_req, tlvs, sizeof(tlvs), &rlen, &qerr, 20000);
	if ((v = tlv_find(tlvs, rlen, 0x01, &vl)) != NULL && vl >= 4)
		cfg_out->handle = q_rd32(v);
	printf("[wds] start_network rc=%d err=0x%x handle=0x%x\n", rc, qerr, cfg_out->handle);
	if (rc != 0 && qerr != 0x1A /* NO_EFFECT / already started */) {
		if ((v = tlv_find(tlvs, rlen, 0x10, &vl)) != NULL && vl >= 2)
			printf("[wds] call_end_reason=%u\n", q_rd16(v));
		if ((v = tlv_find(tlvs, rlen, 0x11, &vl)) != NULL && vl >= 4)
			printf("[wds] verbose_call_end_reason type=%u reason=%u\n", q_rd16(v), q_rd16(v + 2));
		qmi_release_cid(ctx, QMI_SVC_WDS, wds_cid);
		return -ENETUNREACH;
	}

	/* Poll Get Current Settings while the PDP context settles.  NAS can
	 * already report PS attached while the data call still answers
	 * OUT_OF_CALL (0x0f) for several seconds after Start Network. */
	struct tlv_buf cur_req = {0};
	tlv_add_u32(&cur_req, 0x10, 0x000003F0U);
	for (int attempt = 0; attempt < 30; attempt++) {
		rc = qmi_txn(ctx, QMI_SVC_WDS, wds_cid, 0x002D, &cur_req, tlvs, sizeof(tlvs), &rlen, &qerr, 5000);
		if (rc == 0)
			break;
		struct timespec ts = { .tv_sec = 1, .tv_nsec = 0 };
		nanosleep(&ts, NULL);
	}
	if (rc != 0) {
		fprintf(stderr, "[wds] get_current_settings failed rc=%d qmi_err=0x%x\n", rc, qerr);
		qmi_release_cid(ctx, QMI_SVC_WDS, wds_cid);
		return -EIO;
	}

	if ((v = tlv_find(tlvs, rlen, 0x1E, &vl)) != NULL && vl >= 4)
		cfg_out->ip.s_addr = htonl(q_rd32(v));
	if ((v = tlv_find(tlvs, rlen, 0x20, &vl)) != NULL && vl >= 4)
		cfg_out->gw.s_addr = htonl(q_rd32(v));
	if ((v = tlv_find(tlvs, rlen, 0x21, &vl)) != NULL && vl >= 4)
		cfg_out->mask.s_addr = htonl(q_rd32(v));
	if ((v = tlv_find(tlvs, rlen, 0x15, &vl)) != NULL && vl >= 4)
		cfg_out->dns1.s_addr = htonl(q_rd32(v));
	if ((v = tlv_find(tlvs, rlen, 0x16, &vl)) != NULL && vl >= 4)
		cfg_out->dns2.s_addr = htonl(q_rd32(v));
	if ((v = tlv_find(tlvs, rlen, 0x29, &vl)) != NULL && vl >= 4)
		cfg_out->mtu = q_rd32(v);
	if (cfg_out->mtu == 0)
		cfg_out->mtu = 1500;

	/* Keep WDS handle alive; releasing WDS CID tears down the session on some QMI targets */
	return 0;
}

static int encode_sms_submit_pdu(const char *to, const char *text, uint8_t *pdu, size_t cap, size_t *len_out)
{
	char digits[32];
	size_t nd = 0;
	int international = (to[0] == '+');

	for (size_t i = 0; to[i] != '\0'; i++) {
		if (isdigit((unsigned char)to[i])) {
			if (nd + 1 >= sizeof(digits))
				return -EINVAL;
			digits[nd++] = to[i];
		}
	}
	if (nd == 0 || nd > 20)
		return -EINVAL;

	size_t text_len = strlen(text);
	if (text_len > 160)
		return -E2BIG;

	size_t off = 0;
	if (off + 8 + ((nd + 1) / 2) + text_len >= cap)
		return -ENOSPC;

	pdu[off++] = 0x00;                          /* SMSC len = 0 (use SIM SMSC) */
	pdu[off++] = 0x01;                          /* SMS-SUBMIT */
	pdu[off++] = 0x00;                          /* TP-MR */
	pdu[off++] = (uint8_t)nd;                   /* TP-DA digit count */
	pdu[off++] = international ? 0x91U : 0x81U; /* TON/NPI */

	for (size_t i = 0; i < nd; i += 2) {
		uint8_t d0 = (uint8_t)(digits[i] - '0');
		uint8_t d1 = (i + 1 < nd) ? (uint8_t)(digits[i + 1] - '0') : 0x0FU;
		pdu[off++] = (uint8_t)((d1 << 4) | d0);
	}

	pdu[off++] = 0x00; /* TP-PID */
	pdu[off++] = 0x00; /* TP-DCS (GSM 7-bit) */
	pdu[off++] = (uint8_t)text_len;

	/* Pack 7-bit ASCII (standard subset matching GSM 7-bit) */
	uint32_t acc = 0;
	int bits = 0;
	for (size_t i = 0; i < text_len; i++) {
		uint8_t c = (uint8_t)text[i] & 0x7FU;
		acc |= ((uint32_t)c) << bits;
		bits += 7;
		while (bits >= 8) {
			pdu[off++] = (uint8_t)(acc & 0xFFU);
			acc >>= 8;
			bits -= 8;
		}
	}
	if (bits > 0)
		pdu[off++] = (uint8_t)(acc & 0xFFU);

	*len_out = off;
	return 0;
}

int mav10_qmi_send_sms(struct mav10_qmi_ctx *ctx, const char *to, const char *text)
{
	uint8_t wms_cid = 0;
	uint8_t pdu[256];
	size_t pdu_len = 0;
	uint8_t val[260];
	uint8_t tlvs[256];
	size_t rlen = 0;
	uint16_t qerr = 0, vl = 0;
	int rc;

	if ((rc = encode_sms_submit_pdu(to, text, pdu, sizeof(pdu), &pdu_len)) < 0)
		return rc;
	if ((rc = qmi_alloc_cid(ctx, QMI_SVC_WMS, &wms_cid)) < 0)
		return rc;

	val[0] = 0x06; /* GW point-to-point */
	q_wr16(val + 1, (uint16_t)pdu_len);
	memcpy(val + 3, pdu, pdu_len);

	struct tlv_buf req = {0};
	tlv_add(&req, 0x01, val, (uint16_t)(3U + pdu_len));
	rc = qmi_txn(ctx, QMI_SVC_WMS, wms_cid, 0x0020, &req, tlvs, sizeof(tlvs), &rlen, &qerr, 15000);
	if (rc != 0) {
		fprintf(stderr, "[wms] Raw Send failed rc=%d qmi_err=0x%x\n", rc, qerr);
		qmi_release_cid(ctx, QMI_SVC_WMS, wms_cid);
		return -EIO;
	}
	uint16_t msg_id = 0;
	const uint8_t *v = tlv_find(tlvs, rlen, 0x01, &vl);
	if (v && vl >= 2)
		msg_id = q_rd16(v);
	printf("[wms] SMS sent (message_id=%u)\n", msg_id);
	qmi_release_cid(ctx, QMI_SVC_WMS, wms_cid);
	return 0;
}

int mav10_selftest_qmi(void)
{
	uint8_t pdu[64];
	size_t plen = 0;
	/* Verify leading 0x00 SMSC length, SMS-SUBMIT, +33600000000 and GSM 7-bit "Hi" */
	if (encode_sms_submit_pdu("+33600000000", "Hi", pdu, sizeof(pdu), &plen) != 0)
		return -1;
	static const uint8_t expected[] = {
		0x00, 0x01, 0x00, 0x0B, 0x91,
		0x33, 0x06, 0x00, 0x00, 0x00, 0xF0,
		0x00, 0x00, 0x02, 0xC8, 0x34
	};
	if (plen != sizeof(expected) || memcmp(pdu, expected, sizeof(expected)) != 0)
		return -1;

	/* Verify NAS Serving System TLV 0x01 radio_if decoding */
	uint8_t reg = 0, cs = 0, ps = 0, rat = 0;
	static const uint8_t nas_lte[] = { 1, 1, 1, 2, 1, 8 };
	static const uint8_t nas_none[] = { 2, 2, 2, 0, 0 };
	static const uint8_t nas_short[] = { 1, 1, 1, 2 };
	if (parse_nas_serving_system(nas_lte, sizeof(nas_lte), &reg, &cs, &ps, &rat) != 0 ||
	    reg != 1 || cs != 1 || ps != 1 || rat != 8)
		return -1;
	if (parse_nas_serving_system(nas_none, sizeof(nas_none), &reg, &cs, &ps, &rat) != 0 ||
	    reg != 2 || cs != 2 || ps != 2 || rat != 0)
		return -1;
	if (parse_nas_serving_system(nas_short, sizeof(nas_short), &reg, &cs, &ps, &rat) == 0)
		return -1;
	return 0;
}
