/* SPDX-License-Identifier: GPL-2.0-only */
#include "sahara.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SAHARA_HELLO        0x01U
#define SAHARA_HELLO_RESP   0x02U
#define SAHARA_READ_DATA    0x03U
#define SAHARA_END_IMAGE_TX 0x04U
#define SAHARA_DONE         0x05U
#define SAHARA_DONE_RESP    0x06U
#define SAHARA_RESET_RESP   0x08U
#define SAHARA_READ_DATA_64 0x12U

#define APPLE_CMD_0XA0      0xA0U
#define APPLE_CMD_0XA1      0xA1U
#define APPLE_CMD_0XA2      0xA2U
#define APPLE_CMD_0XA3      0xA3U
#define APPLE_CMD_0XA4      0xA4U
#define APPLE_CMD_0XA5      0xA5U
#define APPLE_CMD_0XA6      0xA6U

static inline uint32_t get_le32(const uint8_t *p)
{
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint64_t get_le64(const uint8_t *p)
{
	uint64_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static double now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_ms(int ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

static int read_sysfs_token(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	ssize_t r = read(fd, buf, sz - 1);
	close(fd);
	if (r <= 0)
		return -1;
	buf[r] = '\0';
	while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' || buf[r - 1] == ' '))
		buf[--r] = '\0';
	return 0;
}

int mav10_usb_has_device(const char *vid, const char *pid)
{
	DIR *dir = opendir("/sys/bus/usb/devices");
	struct dirent *de;
	int found = 0;

	if (!dir)
		return 0;
	while ((de = readdir(dir)) != NULL) {
		char pv[320], pp[320], vbuf[32], pbuf[32];
		if (de->d_name[0] == '.')
			continue;
		if (strlen(de->d_name) > 256)
			continue;
		snprintf(pv, sizeof(pv), "/sys/bus/usb/devices/%s/idVendor", de->d_name);
		snprintf(pp, sizeof(pp), "/sys/bus/usb/devices/%s/idProduct", de->d_name);
		if (read_sysfs_token(pv, vbuf, sizeof(vbuf)) == 0 &&
		    read_sysfs_token(pp, pbuf, sizeof(pbuf)) == 0 &&
		    strcmp(vbuf, vid) == 0 && strcmp(pbuf, pid) == 0) {
			found = 1;
			break;
		}
	}
	closedir(dir);
	return found;
}

static int open_raw_tty(const char *path)
{
	struct termios tio;
	int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (tcgetattr(fd, &tio) == 0) {
		tio.c_iflag &= ~(unsigned)(IGNBRK | BRKINT | PARMRK | ISTRIP |
					   INLCR | IGNCR | ICRNL | IXON);
		tio.c_oflag &= ~(unsigned)OPOST;
		tio.c_lflag &= ~(unsigned)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
		tio.c_cflag &= ~(unsigned)(CSIZE | PARENB);
		tio.c_cflag |= (CS8 | CLOCAL | CREAD);
		tio.c_cc[VMIN] = 1;
		tio.c_cc[VTIME] = 0;
		cfsetispeed(&tio, B115200);
		cfsetospeed(&tio, B115200);
		tcsetattr(fd, TCSANOW, &tio);
	}
	return fd;
}

/* Returns >0 bytes read, 0 on EOF/disconnect, -ETIMEDOUT on timeout, <0 on error */
static int tty_read_exact(int fd, uint8_t *buf, size_t len, int timeout_ms)
{
	size_t done = 0;
	double deadline = now_sec() + (double)timeout_ms / 1000.0;

	while (done < len) {
		int rem_ms = (int)((deadline - now_sec()) * 1000.0);
		if (rem_ms <= 0)
			return -ETIMEDOUT;

		struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLERR | POLLHUP };
		int pr = poll(&pfd, 1, rem_ms);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (pr == 0)
			return -ETIMEDOUT;

		ssize_t r = read(fd, buf + done, len - done);
		if (r > 0) {
			done += (size_t)r;
			continue;
		}
		if (r == 0)
			return 0;
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			continue;
		if (errno == EIO || errno == ENODEV || errno == ENXIO)
			return 0;
		return -errno;
	}
	return 1;
}

static int tty_write_all(int fd, const uint8_t *buf, size_t len, int timeout_ms)
{
	size_t done = 0;
	double deadline = now_sec() + (double)timeout_ms / 1000.0;

	while (done < len) {
		ssize_t w = write(fd, buf + done, len - done);
		if (w > 0) {
			done += (size_t)w;
			continue;
		}
		if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
			return -errno;

		int rem_ms = (int)((deadline - now_sec()) * 1000.0);
		if (rem_ms <= 0)
			return -ETIMEDOUT;
		struct pollfd pfd = { .fd = fd, .events = POLLOUT };
		int pr = poll(&pfd, 1, rem_ms);
		if (pr < 0 && errno != EINTR)
			return -errno;
		if (pr == 0)
			return -ETIMEDOUT;
	}
	return 0;
}

static int wait_mission_mode(const char *cdc_wdm_path, int timeout_ms)
{
	double deadline = now_sec() + (double)timeout_ms / 1000.0;
	while (now_sec() < deadline) {
		if (mav10_usb_has_device("05c6", "9011") && access(cdc_wdm_path, F_OK) == 0)
			return 0;
		sleep_ms(100);
	}
	return -ETIMEDOUT;
}

static int wait_tty_or_mission(const char *tty_path, const char *cdc_wdm_path, int timeout_ms)
{
	double deadline = now_sec() + (double)timeout_ms / 1000.0;
	while (now_sec() < deadline) {
		if (mav10_usb_has_device("05c6", "9011") && access(cdc_wdm_path, F_OK) == 0)
			return 1;
		if (mav10_usb_has_device("05c6", "9008") && access(tty_path, F_OK) == 0)
			return 0;
		sleep_ms(100);
	}
	return -ETIMEDOUT;
}

int mav10_sahara_boot(const char *tty_path, const char *cdc_wdm_path,
		      const struct mav10_fw_set *fw)
{
	if (mav10_usb_has_device("05c6", "9011") && access(cdc_wdm_path, F_OK) == 0) {
		printf("[sahara] modem already in mission mode (05c6:9011)\n");
		return 0;
	}

	int w = wait_tty_or_mission(tty_path, cdc_wdm_path, 10000);
	if (w == 1) {
		printf("[sahara] modem reached mission mode (05c6:9011)\n");
		return 0;
	}
	if (w < 0) {
		fprintf(stderr, "[sahara] timed out waiting for %s (05c6:9008)\n", tty_path);
		return w;
	}

	int fd = open_raw_tty(tty_path);
	if (fd < 0) {
		fprintf(stderr, "[sahara] failed to open %s: %s\n", tty_path, strerror(-fd));
		return fd;
	}

	double start = now_sec();
	uint8_t body[4096];
	int session = 0;

	while (now_sec() - start < 120.0) {
		uint8_t hdr[8];
		int rc = tty_read_exact(fd, hdr, sizeof(hdr), 15000);
		if (rc == 0) {
			close(fd);
			fd = -1;
			w = wait_tty_or_mission(tty_path, cdc_wdm_path, 12000);
			if (w == 1) {
				printf("[sahara] AMSS enumerated (05c6:9011) in %.2fs\n", now_sec() - start);
				return 0;
			}
			if (w < 0) {
				fprintf(stderr, "[sahara] device disappeared after disconnect\n");
				return w;
			}
			fd = open_raw_tty(tty_path);
			if (fd < 0)
				return fd;
			continue;
		}
		if (rc < 0) {
			close(fd);
			if (mav10_usb_has_device("05c6", "9011") && access(cdc_wdm_path, F_OK) == 0)
				return 0;
			fprintf(stderr, "[sahara] read header failed: %s\n", strerror(-rc));
			return rc;
		}

		uint32_t cmd = get_le32(hdr + 0);
		uint32_t length = get_le32(hdr + 4);
		if (length < 8 || length > sizeof(body) + 8) {
			fprintf(stderr, "[sahara] invalid packet cmd=0x%x len=%u\n", cmd, length);
			close(fd);
			return -EPROTO;
		}
		size_t blen = length - 8U;
		if (blen > 0) {
			rc = tty_read_exact(fd, body, blen, 15000);
			if (rc <= 0) {
				close(fd);
				fprintf(stderr, "[sahara] truncated packet cmd=0x%x\n", cmd);
				return rc == 0 ? -ECONNRESET : rc;
			}
		}

		if (cmd == SAHARA_HELLO && blen >= 16) {
			uint32_t ver = get_le32(body + 0);
			uint32_t min_ver = get_le32(body + 4);
			uint32_t max_cmd = get_le32(body + 8);
			uint32_t mode = get_le32(body + 12);
			session++;
			printf("[sahara] <- HELLO #%d ver=%u min=%u max_cmd=0x%x mode=%u\n",
			       session, ver, min_ver, max_cmd, mode);
			uint8_t resp[48] = {0};
			put_le32(resp + 0, SAHARA_HELLO_RESP);
			put_le32(resp + 4, 48);
			put_le32(resp + 8, 2);
			put_le32(resp + 12, 1);
			put_le32(resp + 16, 0);
			put_le32(resp + 20, mode);
			if ((rc = tty_write_all(fd, resp, sizeof(resp), 5000)) < 0) {
				close(fd);
				return rc;
			}
		} else if ((cmd == SAHARA_READ_DATA && blen >= 12) ||
			   (cmd == SAHARA_READ_DATA_64 && blen >= 24)) {
			uint64_t img_id, offset, req_len;
			if (cmd == SAHARA_READ_DATA) {
				img_id = get_le32(body + 0);
				offset = get_le32(body + 4);
				req_len = get_le32(body + 8);
			} else {
				img_id = get_le64(body + 0);
				offset = get_le64(body + 8);
				req_len = get_le64(body + 16);
			}
			const struct mav10_image *img = mav10_find_image(fw, (uint32_t)img_id);
			if (!img) {
				fprintf(stderr, "[sahara] requested unknown image_id=%llu\n",
					(unsigned long long)img_id);
				close(fd);
				return -ENOENT;
			}
			if (offset > img->len || req_len > img->len - offset) {
				fprintf(stderr, "[sahara] out-of-bounds read for %s\n", img->name);
				close(fd);
				return -ERANGE;
			}
			if ((rc = tty_write_all(fd, img->data + offset, (size_t)req_len, 15000)) < 0) {
				close(fd);
				return rc;
			}
		} else if (cmd == SAHARA_END_IMAGE_TX && blen >= 8) {
			uint32_t img_id = get_le32(body + 0);
			uint32_t status = get_le32(body + 4);
			const struct mav10_image *img = mav10_find_image(fw, img_id);
			printf("[sahara] <- END_IMAGE_TX id=0x%x (%s) status=0x%x\n",
			       img_id, img ? img->name : "?", status);
			if (status != 0) {
				close(fd);
				return -EIO;
			}
			uint8_t done[8];
			put_le32(done + 0, SAHARA_DONE);
			put_le32(done + 4, 8);
			if ((rc = tty_write_all(fd, done, sizeof(done), 5000)) < 0) {
				close(fd);
				return rc;
			}
		} else if (cmd == SAHARA_DONE_RESP && blen >= 4) {
			uint32_t tx_status = get_le32(body + 0);
			printf("[sahara] <- DONE_RESP status=%u (%.2fs)\n", tx_status, now_sec() - start);
			if (wait_mission_mode(cdc_wdm_path, 500) == 0) {
				close(fd);
				return 0;
			}
		} else if (cmd == APPLE_CMD_0XA0) {
			uint8_t resp[12];
			put_le32(resp + 0, APPLE_CMD_0XA1);
			put_le32(resp + 4, 12);
			put_le32(resp + 8, 0);
			if ((rc = tty_write_all(fd, resp, sizeof(resp), 5000)) < 0) {
				close(fd);
				return rc;
			}
			printf("[sahara] <- 0xA0 -> 0xA1\n");
		} else if (cmd == APPLE_CMD_0XA2) {
			size_t pkt_len = 8U + fw->bbticket_len;
			uint8_t *pkt = malloc(pkt_len);
			if (!pkt) {
				close(fd);
				return -ENOMEM;
			}
			put_le32(pkt + 0, APPLE_CMD_0XA3);
			put_le32(pkt + 4, (uint32_t)pkt_len);
			memcpy(pkt + 8, fw->bbticket, fw->bbticket_len);
			rc = tty_write_all(fd, pkt, pkt_len, 5000);
			free(pkt);
			if (rc < 0) {
				close(fd);
				return rc;
			}
			printf("[sahara] <- 0xA2 -> APPLE_0xA3 (bbticket, %zu B)\n", fw->bbticket_len);
		} else if (cmd == APPLE_CMD_0XA5) {
			uint8_t resp[8];
			put_le32(resp + 0, APPLE_CMD_0XA6);
			put_le32(resp + 4, 8);
			if ((rc = tty_write_all(fd, resp, sizeof(resp), 5000)) < 0) {
				close(fd);
				return rc;
			}
			printf("[sahara] <- 0xA5 -> 0xA6\n");
		} else if (cmd == APPLE_CMD_0XA4) {
			uint8_t done[8];
			put_le32(done + 0, SAHARA_DONE);
			put_le32(done + 4, 8);
			if ((rc = tty_write_all(fd, done, sizeof(done), 5000)) < 0) {
				close(fd);
				return rc;
			}
			printf("[sahara] <- 0xA4 -> DONE\n");
		} else if (cmd == SAHARA_RESET_RESP) {
			close(fd);
			fd = -1;
			if (wait_mission_mode(cdc_wdm_path, 12000) == 0) {
				printf("[sahara] AMSS enumerated (05c6:9011) in %.2fs\n", now_sec() - start);
				return 0;
			}
			return -ETIMEDOUT;
		} else {
			fprintf(stderr, "[sahara] unexpected cmd=0x%x len=%u\n", cmd, length);
			close(fd);
			return -EPROTO;
		}
	}

	if (fd >= 0)
		close(fd);
	return -ETIMEDOUT;
}
