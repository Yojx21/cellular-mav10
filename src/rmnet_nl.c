/* SPDX-License-Identifier: GPL-2.0-only */
#define _DEFAULT_SOURCE
#include "rmnet_nl.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef RMNET_FLAGS_INGRESS_DEAGGREGATION
#define RMNET_FLAGS_INGRESS_DEAGGREGATION (1U << 0)
#endif
#ifndef RMNET_FLAGS_EGRESS_APPLE_TRAILER
#define RMNET_FLAGS_EGRESS_APPLE_TRAILER (1U << 6)
#endif

static int write_sysfs_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return -errno;
	size_t len = strlen(val);
	ssize_t w = write(fd, val, len);
	int saved = errno;
	close(fd);
	return (w == (ssize_t)len) ? 0 : -(saved ? saved : EIO);
}

static int if_set_flags_mtu(const char *ifname, short add_flags, short del_flags, int mtu)
{
	struct ifreq ifr;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -errno;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	ifr.ifr_flags = (short)((ifr.ifr_flags | add_flags) & ~del_flags);
	if (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	if (mtu > 0) {
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
		ifr.ifr_mtu = mtu;
		if (ioctl(fd, SIOCSIFMTU, &ifr) < 0) {
			int e = errno;
			close(fd);
			return -e;
		}
	}
	close(fd);
	return 0;
}

int mav10_rmnet_prepare_parent(const char *parent_if)
{
	char path[256];
	int rc;

	rc = if_set_flags_mtu(parent_if, 0, IFF_UP, 0);
	if (rc < 0) {
		fprintf(stderr, "[net] failed to bring %s down: %s\n", parent_if, strerror(-rc));
		return rc;
	}

	snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/disable_ipv6", parent_if);
	(void)write_sysfs_str(path, "1\n");

	/*
	 * qmi_wwan ports need raw-IP and pass-through mode. An MHI netdev
	 * (Mav13 mhi_hwip0) has no QMI function and passes IP natively.
	 */
	snprintf(path, sizeof(path), "/sys/class/net/%s/qmi/raw_ip", parent_if);
	rc = write_sysfs_str(path, "Y\n");
	if (rc == -ENOENT) {
		rc = 0;
	} else if (rc < 0) {
		fprintf(stderr, "[net] failed to set raw_ip=Y on %s: %s\n", parent_if, strerror(-rc));
		return rc;
	} else {
		snprintf(path, sizeof(path), "/sys/class/net/%s/qmi/pass_through", parent_if);
		if ((rc = write_sysfs_str(path, "Y\n")) < 0) {
			fprintf(stderr, "[net] failed to set pass_through=Y on %s: %s\n", parent_if, strerror(-rc));
			return rc;
		}
	}

	rc = if_set_flags_mtu(parent_if, IFF_UP, 0, 16383);
	if (rc < 0) {
		fprintf(stderr, "[net] failed to configure %s up/mtu: %s\n", parent_if, strerror(-rc));
		return rc;
	}
	return 0;
}

static struct rtattr *nl_tail(struct nlmsghdr *nlh)
{
	return (struct rtattr *)((uint8_t *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));
}

static int nl_addattr(struct nlmsghdr *nlh, size_t maxlen, int type, const void *data, size_t len)
{
	size_t rta_len = RTA_LENGTH(len);
	if (NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(rta_len) > maxlen)
		return -ENOMEM;
	struct rtattr *rta = nl_tail(nlh);
	rta->rta_type = (unsigned short)type;
	rta->rta_len = (unsigned short)rta_len;
	if (len > 0 && data)
		memcpy(RTA_DATA(rta), data, len);
	nlh->nlmsg_len = (uint32_t)(NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(rta_len));
	return 0;
}

static struct rtattr *nl_nest_begin(struct nlmsghdr *nlh, size_t maxlen, int type)
{
	struct rtattr *nest = nl_tail(nlh);
	if (nl_addattr(nlh, maxlen, type, NULL, 0) < 0)
		return NULL;
	return nest;
}

static void nl_nest_end(struct nlmsghdr *nlh, struct rtattr *nest)
{
	nest->rta_len = (unsigned short)((uint8_t *)nl_tail(nlh) - (uint8_t *)nest);
}

static int nl_talk(int fd, struct nlmsghdr *nlh)
{
	struct sockaddr_nl sa = { .nl_family = AF_NETLINK };
	struct iovec iov = { .iov_base = nlh, .iov_len = nlh->nlmsg_len };
	struct msghdr msg = { .msg_name = &sa, .msg_namelen = sizeof(sa), .msg_iov = &iov, .msg_iovlen = 1 };

	if (sendmsg(fd, &msg, 0) < 0)
		return -errno;

	uint8_t rxbuf[4096];
	ssize_t r = recv(fd, rxbuf, sizeof(rxbuf), 0);
	if (r < 0)
		return -errno;
	struct nlmsghdr *rh = (struct nlmsghdr *)rxbuf;
	if (!NLMSG_OK(rh, (size_t)r) || rh->nlmsg_type != NLMSG_ERROR)
		return -EPROTO;
	struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(rh);
	return err->error;
}

static int nl_open(void)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return -errno;
	struct sockaddr_nl local = { .nl_family = AF_NETLINK };
	if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	return fd;
}

static uint8_t mask_to_prefix(struct in_addr mask)
{
	uint32_t m = ntohl(mask.s_addr);
	uint8_t p = 0;
	while (m & 0x80000000U) {
		p++;
		m <<= 1;
	}
	return p ? p : 32;
}

int mav10_rmnet_setup(const char *parent_if, const char *rmnet_if,
		      uint16_t mux_id, const struct mav10_net_cfg *cfg)
{
	unsigned int parent_idx = if_nametoindex(parent_if);
	if (parent_idx == 0)
		return -ENODEV;

	int nl = nl_open();
	if (nl < 0)
		return nl;

	/* Delete any stale rmnet interface of the same name */
	unsigned int existing = if_nametoindex(rmnet_if);
	if (existing != 0) {
		struct {
			struct nlmsghdr nlh;
			struct ifinfomsg ifm;
		} del_req;
		memset(&del_req, 0, sizeof(del_req));
		del_req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
		del_req.nlh.nlmsg_type = RTM_DELLINK;
		del_req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
		del_req.nlh.nlmsg_seq = 1;
		del_req.ifm.ifi_family = AF_UNSPEC;
		del_req.ifm.ifi_index = (int)existing;
		(void)nl_talk(nl, &del_req.nlh);
	}

	uint8_t buf[512];
	memset(buf, 0, sizeof(buf));
	struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
	struct ifinfomsg *ifm = NLMSG_DATA(nlh);
	nlh->nlmsg_len = NLMSG_LENGTH(sizeof(*ifm));
	nlh->nlmsg_type = RTM_NEWLINK;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL;
	nlh->nlmsg_seq = 2;
	ifm->ifi_family = AF_UNSPEC;

	uint32_t link_idx = parent_idx;
	nl_addattr(nlh, sizeof(buf), IFLA_LINK, &link_idx, sizeof(link_idx));
	nl_addattr(nlh, sizeof(buf), IFLA_IFNAME, rmnet_if, strlen(rmnet_if) + 1);

	struct rtattr *li = nl_nest_begin(nlh, sizeof(buf), IFLA_LINKINFO);
	nl_addattr(nlh, sizeof(buf), IFLA_INFO_KIND, "rmnet", 6);
	struct rtattr *data = nl_nest_begin(nlh, sizeof(buf), IFLA_INFO_DATA);
	nl_addattr(nlh, sizeof(buf), IFLA_RMNET_MUX_ID, &mux_id, sizeof(mux_id));
	struct ifla_rmnet_flags rflags = {
		.flags = RMNET_FLAGS_INGRESS_DEAGGREGATION | RMNET_FLAGS_EGRESS_APPLE_TRAILER,
		.mask = RMNET_FLAGS_INGRESS_DEAGGREGATION | RMNET_FLAGS_EGRESS_APPLE_TRAILER,
	};
	nl_addattr(nlh, sizeof(buf), IFLA_RMNET_FLAGS, &rflags, sizeof(rflags));
	nl_nest_end(nlh, data);
	nl_nest_end(nlh, li);

	int rc = nl_talk(nl, nlh);
	if (rc < 0) {
		fprintf(stderr, "[net] RTM_NEWLINK(%s) failed: %s\n", rmnet_if, strerror(-rc));
		close(nl);
		return rc;
	}

	unsigned int rmnet_idx = if_nametoindex(rmnet_if);
	if (rmnet_idx == 0) {
		close(nl);
		return -ENODEV;
	}

	rc = if_set_flags_mtu(rmnet_if, IFF_UP, 0, (int)cfg->mtu);
	if (rc < 0) {
		fprintf(stderr, "[net] failed to bring %s up: %s\n", rmnet_if, strerror(-rc));
		close(nl);
		return rc;
	}

	/* Add IPv4 address */
	memset(buf, 0, sizeof(buf));
	nlh = (struct nlmsghdr *)buf;
	struct ifaddrmsg *ifa = NLMSG_DATA(nlh);
	nlh->nlmsg_len = NLMSG_LENGTH(sizeof(*ifa));
	nlh->nlmsg_type = RTM_NEWADDR;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE;
	nlh->nlmsg_seq = 3;
	ifa->ifa_family = AF_INET;
	ifa->ifa_prefixlen = mask_to_prefix(cfg->mask);
	ifa->ifa_index = rmnet_idx;
	nl_addattr(nlh, sizeof(buf), IFA_LOCAL, &cfg->ip.s_addr, sizeof(cfg->ip.s_addr));
	nl_addattr(nlh, sizeof(buf), IFA_ADDRESS, &cfg->ip.s_addr, sizeof(cfg->ip.s_addr));
	rc = nl_talk(nl, nlh);
	if (rc < 0 && rc != -EEXIST) {
		fprintf(stderr, "[net] RTM_NEWADDR(%s) failed: %s\n", rmnet_if, strerror(-rc));
		close(nl);
		return rc;
	}

	/* Add default IPv4 route */
	memset(buf, 0, sizeof(buf));
	nlh = (struct nlmsghdr *)buf;
	struct rtmsg *rtm = NLMSG_DATA(nlh);
	nlh->nlmsg_len = NLMSG_LENGTH(sizeof(*rtm));
	nlh->nlmsg_type = RTM_NEWROUTE;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE;
	nlh->nlmsg_seq = 4;
	rtm->rtm_family = AF_INET;
	rtm->rtm_table = RT_TABLE_MAIN;
	rtm->rtm_protocol = RTPROT_BOOT;
	rtm->rtm_scope = cfg->gw.s_addr ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK;
	rtm->rtm_type = RTN_UNICAST;
	uint32_t oif = rmnet_idx;
	nl_addattr(nlh, sizeof(buf), RTA_OIF, &oif, sizeof(oif));
	if (cfg->gw.s_addr)
		nl_addattr(nlh, sizeof(buf), RTA_GATEWAY, &cfg->gw.s_addr, sizeof(cfg->gw.s_addr));
	rc = nl_talk(nl, nlh);
	if (rc < 0 && rc != -EEXIST) {
		fprintf(stderr, "[net] RTM_NEWROUTE(default dev %s) failed: %s\n", rmnet_if, strerror(-rc));
		close(nl);
		return rc;
	}

	close(nl);

	char ip_s[INET_ADDRSTRLEN], gw_s[INET_ADDRSTRLEN], d1_s[INET_ADDRSTRLEN], d2_s[INET_ADDRSTRLEN];
	inet_ntop(AF_INET, &cfg->ip, ip_s, sizeof(ip_s));
	inet_ntop(AF_INET, &cfg->gw, gw_s, sizeof(gw_s));
	inet_ntop(AF_INET, &cfg->dns1, d1_s, sizeof(d1_s));
	inet_ntop(AF_INET, &cfg->dns2, d2_s, sizeof(d2_s));
	printf("[net] %s up: ip=%s/%u gw=%s mtu=%u dns=%s,%s flags=deagg|apple_trailer mux_id=%u\n",
	       rmnet_if, ip_s, mask_to_prefix(cfg->mask), gw_s, cfg->mtu, d1_s, d2_s, mux_id);
	return 0;
}
