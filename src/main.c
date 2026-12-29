/* SPDX-License-Identifier: GPL-2.0-only */
#include "apfs_ro.h"
#include "qmi.h"
#include "rmnet_nl.h"
#include "sahara.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_COMPAT_PATH "/proc/device-tree/compatible"
#define DEFAULT_TICKET_PATH "/var/lib/cellular/activation-ticket.der"

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s <command> [options]\n"
		"Commands:\n"
		"  check-board [--compat PATH]\n"
		"  boot        [--blk DEV | --fw-dir DIR] [--tty DEV | --sahara DEV] [--cdc DEV]\n"
		"  activate    --ticket FILE [--cdc DEV]\n"
		"  status      [--cdc DEV] [--online]\n"
		"  data-up     [--apn APN] [--cdc DEV] [--iface IF] [--rmnet rmnet0] [--mux-id 1]\n"
		"  sms         --to NUMBER --text MSG [--cdc DEV]\n"
		"  up          [--ticket FILE] [--blk DEV | --fw-dir DIR] [--tty DEV] [--sahara DEV]\n"
		"              [--cdc DEV] [--apn APN] [--wait-reg 25] [--no-data]\n"
		"Mav10 defaults: --fw-dir /usr/lib/firmware/apple/mav10 --tty /dev/ttyUSB0 --cdc /dev/cdc-wdm0 (auto --iface from --cdc, fallback wwan0)\n"
		"Mav13 defaults: --fw-dir /usr/lib/firmware/apple/mav13 --sahara /dev/wwan0sahara0 --cdc /dev/wwan0qmi0 --iface mhi_hwip0\n",
		prog);
}

enum board_kind {
	BOARD_NONE,
	BOARD_MAV10,
	BOARD_MAV13,
};

static int token_is(const char *buf, size_t len, const char *name)
{
	size_t nlen = strlen(name);
	return len == nlen && memcmp(buf, name, nlen) == 0;
}

static enum board_kind board_classify(const char *buf, size_t len)
{
	size_t pos = 0;
	enum board_kind kind = BOARD_NONE;

	while (pos < len) {
		size_t slen = strnlen(buf + pos, len - pos);
		if (slen > 0) {
			if (token_is(buf + pos, slen, "apple,n69u") ||
			    token_is(buf + pos, slen, "apple,n69"))
				return BOARD_MAV10;
			if (token_is(buf + pos, slen, "apple,n66") ||
			    token_is(buf + pos, slen, "apple,n66m") ||
			    token_is(buf + pos, slen, "apple,n71") ||
			    token_is(buf + pos, slen, "apple,n71m"))
				kind = BOARD_MAV13;
		}
		pos += slen + 1;
	}
	return kind;
}

static enum board_kind detect_board(const char *compat_path)
{
	const char *path = compat_path ? compat_path : DEFAULT_COMPAT_PATH;
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return BOARD_NONE;
	char buf[1024];
	ssize_t n = read(fd, buf, sizeof(buf));
	close(fd);
	if (n <= 0)
		return BOARD_NONE;
	return board_classify(buf, (size_t)n);
}

static int cmd_check_board(const char *compat_path)
{
	return detect_board(compat_path) == BOARD_NONE ? 1 : 0;
}

static int selftest_board(void)
{
	static const char n69u[] = "apple,n69u\0apple,s8000\0";
	static const char n69[] = "apple,n69\0apple,s8003\0";
	static const char n66[] = "apple,n66\0apple,s8000\0";
	static const char n66m[] = "apple,n66m\0apple,s8003\0";
	static const char n71[] = "apple,n71\0apple,s8000\0";
	static const char n71m[] = "apple,n71m\0apple,s8003\0";
	static const char n69x[] = "apple,n69x\0";
	static const char n66x[] = "apple,n66x\0";
	static const char n71x[] = "apple,n71x\0";
	static const char n104[] = "apple,n104\0apple,t8030\0";

	if (board_classify(n69u, sizeof(n69u) - 1) != BOARD_MAV10) return -1;
	if (board_classify(n69, sizeof(n69) - 1) != BOARD_MAV10) return -1;
	if (board_classify(n66, sizeof(n66) - 1) != BOARD_MAV13) return -1;
	if (board_classify(n66m, sizeof(n66m) - 1) != BOARD_MAV13) return -1;
	if (board_classify(n71, sizeof(n71) - 1) != BOARD_MAV13) return -1;
	if (board_classify(n71m, sizeof(n71m) - 1) != BOARD_MAV13) return -1;
	if (board_classify(n69x, sizeof(n69x) - 1) != BOARD_NONE) return -1;
	if (board_classify(n66x, sizeof(n66x) - 1) != BOARD_NONE) return -1;
	if (board_classify(n71x, sizeof(n71x) - 1) != BOARD_NONE) return -1;
	if (board_classify(n104, sizeof(n104) - 1) != BOARD_NONE) return -1;
	if (board_classify("", 0) != BOARD_NONE) return -1;
	return 0;
}

static int read_ticket(const char *path, uint8_t **out, size_t *len_out)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "cannot open ticket %s: %s\n", path, strerror(errno));
		return -errno;
	}
	if (fstat(fd, &st) < 0 || st.st_size <= 0 || st.st_size > 16384) {
		close(fd);
		return -EINVAL;
	}
	size_t sz = (size_t)st.st_size;
	uint8_t *buf = malloc(sz);
	if (!buf) {
		close(fd);
		return -ENOMEM;
	}
	size_t done = 0;
	while (done < sz) {
		ssize_t r = read(fd, buf + done, sz - done);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			free(buf);
			close(fd);
			return -EIO;
		}
		done += (size_t)r;
	}
	close(fd);
	*out = buf;
	*len_out = sz;
	return 0;
}

static void sleep_1s(void)
{
	struct timespec ts = { .tv_sec = 1, .tv_nsec = 0 };
	nanosleep(&ts, NULL);
}

static int wait_for_file(const char *path, int timeout_s)
{
	for (int i = 0; i < timeout_s * 10; i++) {
		if (access(path, F_OK) == 0)
			return 0;
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 100000000L };
		nanosleep(&ts, NULL);
	}
	return -ETIMEDOUT;
}

static void write_dns_state(const struct mav10_net_cfg *cfg)
{
	if (mkdir("/run/cellular", 0755) < 0 && errno != EEXIST)
		return;
	FILE *f = fopen("/run/cellular/dns", "w");
	if (!f)
		return;
	char b[INET_ADDRSTRLEN];
	if (cfg->dns1.s_addr) {
		inet_ntop(AF_INET, &cfg->dns1, b, sizeof(b));
		fprintf(f, "nameserver %s\n", b);
	}
	if (cfg->dns2.s_addr) {
		inet_ntop(AF_INET, &cfg->dns2, b, sizeof(b));
		fprintf(f, "nameserver %s\n", b);
	}
	fclose(f);
}

static int cmd_boot(const char *blk, const char *fw_dir, const char *sahara,
		    const char *tty, const char *cdc)
{
	if (access(cdc, F_OK) == 0) {
		printf("[boot] modem already in mission mode (%s)\n", cdc);
		return 0;
	}

	struct mav10_fw_set fw;
	int rc;
	if (fw_dir) {
		rc = mav10_load_from_dir(fw_dir, &fw);
		if (rc < 0) {
			mav10_fw_free(&fw);
			fprintf(stderr, "[boot] firmware not in %s (%s); reading from iOS APFS\n",
				fw_dir, strerror(-rc));
			rc = mav10_load_from_apfs(blk, &fw);
		}
	} else {
		rc = mav10_load_from_apfs(blk, &fw);
	}
	if (rc < 0)
		return 1;
	rc = mav10_sahara_boot(sahara, tty, cdc, &fw);
	mav10_fw_free(&fw);
	return rc < 0 ? 1 : 0;
}

static int cmd_activate(const char *ticket_path, const char *cdc, int mav13)
{
	uint8_t *tkt = NULL;
	size_t tlen = 0;

	if (ticket_path && read_ticket(ticket_path, &tkt, &tlen) < 0)
		return 1;
	if (wait_for_file(cdc, 10) < 0) {
		fprintf(stderr, "[qmi] %s not found\n", cdc);
		free(tkt);
		return 1;
	}

	struct mav10_qmi_ctx qmi;
	if (qmi_open(&qmi, cdc) < 0) {
		free(tkt);
		return 1;
	}
	int rc = mav10_qmi_activate(&qmi, tkt, tlen, mav13);
	qmi_close(&qmi);
	free(tkt);
	return rc < 0 ? 1 : 0;
}

static int cmd_status(const char *cdc, int ensure_online)
{
	struct mav10_qmi_ctx qmi;
	if (qmi_open(&qmi, cdc) < 0)
		return 1;
	int reg = 0;
	int rc = mav10_qmi_status(&qmi, ensure_online, &reg);
	qmi_close(&qmi);
	return rc < 0 ? 1 : 0;
}

static int resolve_netdev_in_dir(const char *net_dir, char *out, size_t cap)
{
	DIR *d = opendir(net_dir);
	if (!d)
		return -errno;
	struct dirent *ent;
	int rc = -ENOENT;
	while ((ent = readdir(d)) != NULL) {
		if (ent->d_name[0] == '.')
			continue;
		size_t nlen = strlen(ent->d_name);
		if (nlen == 0 || nlen >= cap)
			continue;
		memcpy(out, ent->d_name, nlen + 1);
		rc = 0;
		break;
	}
	closedir(d);
	return rc;
}

static int resolve_qmi_netdev(const char *cdc, char *out, size_t cap)
{
	const char *base = strrchr(cdc, '/');
	base = base ? base + 1 : cdc;
	if (!*base)
		return -EINVAL;
	char net_dir[256];
	int n = snprintf(net_dir, sizeof(net_dir), "/sys/class/usbmisc/%s/device/net", base);
	if (n < 0 || (size_t)n >= sizeof(net_dir))
		return -ENAMETOOLONG;
	return resolve_netdev_in_dir(net_dir, out, cap);
}

static int selftest_netdev(void)
{
	char tmpl[] = "/tmp/mav10-net-XXXXXX";
	if (!mkdtemp(tmpl))
		return -1;
	char buf[IF_NAMESIZE];
	int ok = 0;
	if (resolve_netdev_in_dir(tmpl, buf, sizeof(buf)) != -ENOENT)
		goto out;
	char child[256];
	snprintf(child, sizeof(child), "%s/wwu1i3", tmpl);
	if (mkdir(child, 0755) != 0)
		goto out;
	if (resolve_netdev_in_dir(tmpl, buf, sizeof(buf)) != 0 || strcmp(buf, "wwu1i3") != 0) {
		rmdir(child);
		goto out;
	}
	rmdir(child);
	ok = 1;
out:
	rmdir(tmpl);
	return ok ? 0 : -1;
}

static int cmd_data_up(const char *cdc, const char *apn, const char *user, const char *pass,
		       const char *parent_if, const char *rmnet_if, uint16_t mux_id, int mav13)
{
	char resolved_if[IF_NAMESIZE];
	if (!parent_if) {
		if (mav13) {
			parent_if = "mhi_hwip0";
		} else if (resolve_qmi_netdev(cdc, resolved_if, sizeof(resolved_if)) == 0) {
			printf("[net] resolved %s -> %s\n", cdc, resolved_if);
			parent_if = resolved_if;
		} else {
			parent_if = "wwan0";
		}
	}

	if (mav10_rmnet_prepare_parent(parent_if) < 0)
		return 1;

	struct mav10_qmi_ctx qmi;
	if (qmi_open(&qmi, cdc) < 0)
		return 1;
	struct mav10_net_cfg cfg;
	int rc = mav10_qmi_data_up(&qmi, apn, user, pass, (uint8_t)mux_id, mav13, &cfg);
	qmi_close(&qmi);
	if (rc < 0)
		return 1;

	if (mav10_rmnet_setup(parent_if, rmnet_if, mux_id, &cfg) < 0)
		return 1;
	write_dns_state(&cfg);
	return 0;
}

static int cmd_sms(const char *cdc, const char *to, const char *text)
{
	struct mav10_qmi_ctx qmi;
	if (qmi_open(&qmi, cdc) < 0)
		return 1;
	int rc = mav10_qmi_send_sms(&qmi, to, text);
	qmi_close(&qmi);
	return rc < 0 ? 1 : 0;
}

static int cmd_up(const char *blk, const char *fw_dir, const char *ticket_path,
		  const char *apn, const char *user, const char *pass,
		  const char *sahara, const char *tty, const char *cdc,
		  const char *parent_if, const char *rmnet_if, uint16_t mux_id, int wait_reg_s,
		  int mav13, int no_data)
{
	if (cmd_boot(blk, fw_dir, sahara, tty, cdc) != 0)
		return 1;
	const char *tkt = ticket_path;
	if (!tkt && access(DEFAULT_TICKET_PATH, R_OK) == 0)
		tkt = DEFAULT_TICKET_PATH;
	if (cmd_activate(tkt, cdc, mav13) != 0)
		return 1;
	if (no_data) {
		printf("[up] modem activated; leaving data setup to ModemManager\n");
		return 0;
	}

	struct mav10_qmi_ctx qmi;
	if (qmi_open(&qmi, cdc) < 0)
		return 1;
	int reg = 0;
	if (mav10_qmi_status(&qmi, 1, &reg) < 0) {
		qmi_close(&qmi);
		return 1;
	}
	for (int i = 0; !reg && i < wait_reg_s; i++) {
		sleep_1s();
		if (mav10_qmi_status(&qmi, 0, &reg) < 0) {
			qmi_close(&qmi);
			return 1;
		}
	}
	qmi_close(&qmi);
	if (!reg) {
		fprintf(stderr, "[nas] timed out waiting for network registration (%ds)\n", wait_reg_s);
		return 1;
	}
	return cmd_data_up(cdc, apn, user, pass, parent_if, rmnet_if, mux_id, mav13);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2) {
		usage(argv[0]);
		return 2;
	}

	const char *cmd = argv[1];
	const char *compat = NULL;
	const char *blk = NULL;
	const char *fw_dir = NULL;
	const char *ticket = NULL;
	const char *apn = NULL;
	const char *user = NULL;
	const char *pass = NULL;
	const char *tty = NULL;
	const char *sahara = NULL;
	const char *cdc = NULL;
	const char *parent_if = NULL;
	const char *rmnet_if = "rmnet0";
	const char *to = NULL;
	const char *text = NULL;
	uint16_t mux_id = 1;
	int ensure_online = 0;
	int wait_reg = 25;
	int no_data = 0;
	int tty_explicit = 0;

	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--compat") == 0 && i + 1 < argc) compat = argv[++i];
		else if (strcmp(argv[i], "--blk") == 0 && i + 1 < argc) blk = argv[++i];
		else if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc) fw_dir = argv[++i];
		else if (strcmp(argv[i], "--ticket") == 0 && i + 1 < argc) ticket = argv[++i];
		else if (strcmp(argv[i], "--apn") == 0 && i + 1 < argc) apn = argv[++i];
		else if (strcmp(argv[i], "--user") == 0 && i + 1 < argc) user = argv[++i];
		else if (strcmp(argv[i], "--pass") == 0 && i + 1 < argc) pass = argv[++i];
		else if (strcmp(argv[i], "--tty") == 0 && i + 1 < argc) { tty = argv[++i]; tty_explicit = 1; }
		else if (strcmp(argv[i], "--sahara") == 0 && i + 1 < argc) sahara = argv[++i];
		else if (strcmp(argv[i], "--cdc") == 0 && i + 1 < argc) cdc = argv[++i];
		else if (strcmp(argv[i], "--iface") == 0 && i + 1 < argc) parent_if = argv[++i];
		else if (strcmp(argv[i], "--rmnet") == 0 && i + 1 < argc) rmnet_if = argv[++i];
		else if (strcmp(argv[i], "--to") == 0 && i + 1 < argc) to = argv[++i];
		else if (strcmp(argv[i], "--text") == 0 && i + 1 < argc) text = argv[++i];
		else if (strcmp(argv[i], "--mux-id") == 0 && i + 1 < argc) mux_id = (uint16_t)atoi(argv[++i]);
		else if (strcmp(argv[i], "--wait-reg") == 0 && i + 1 < argc) wait_reg = atoi(argv[++i]);
		else if (strcmp(argv[i], "--online") == 0) ensure_online = 1;
		else if (strcmp(argv[i], "--no-data") == 0) no_data = 1;
		else {
			usage(argv[0]);
			return 2;
		}
	}

	if (strcmp(cmd, "--selftest") == 0) {
		if (mav10_selftest_apfs() != 0 || mav10_selftest_qmi() != 0 ||
		    selftest_board() != 0 || selftest_netdev() != 0) {
			fprintf(stderr, "selftest failed\n");
			return 1;
		}
		printf("cellular-mav10 selftest: OK\n");
		return 0;
	}
	if (strcmp(cmd, "check-board") == 0)
		return cmd_check_board(compat);

	enum board_kind board = detect_board(compat);
	if (!tty)
		tty = "/dev/ttyUSB0";
	if (!cdc)
		cdc = board == BOARD_MAV13 ? "/dev/wwan0qmi0" : "/dev/cdc-wdm0";
	if (!sahara && board == BOARD_MAV13 && !tty_explicit)
		sahara = "/dev/wwan0sahara0";
	if (!fw_dir && !blk) {
		if (board == BOARD_MAV13)
			fw_dir = "/usr/lib/firmware/apple/mav13";
		else if (board == BOARD_MAV10)
			fw_dir = "/usr/lib/firmware/apple/mav10";
	}

	if (strcmp(cmd, "boot") == 0)
		return cmd_boot(blk, fw_dir, sahara, tty, cdc);
	if (strcmp(cmd, "activate") == 0) {
		if (!ticket) { usage(argv[0]); return 2; }
		return cmd_activate(ticket, cdc, board == BOARD_MAV13);
	}
	if (strcmp(cmd, "status") == 0)
		return cmd_status(cdc, ensure_online);
	if (strcmp(cmd, "data-up") == 0)
		return cmd_data_up(cdc, apn, user, pass, parent_if, rmnet_if, mux_id, board == BOARD_MAV13);
	if (strcmp(cmd, "sms") == 0) {
		if (!to || !text) { usage(argv[0]); return 2; }
		return cmd_sms(cdc, to, text);
	}
	if (strcmp(cmd, "up") == 0)
		return cmd_up(blk, fw_dir, ticket, apn, user, pass, sahara, tty, cdc,
			      parent_if, rmnet_if, mux_id, wait_reg, board == BOARD_MAV13, no_data);

	usage(argv[0]);
	return 2;
}
