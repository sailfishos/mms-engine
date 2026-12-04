/*
 * Copyright (C) 2026 Jolla Mobile Ltd
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 */

#define GLOG_MODULE_NAME mms_addr_log

#include "mms_addr.h"

#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <linux/netlink.h>
#include <linux/rtnetlink.h>

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <gutil_log.h>

GLOG_MODULE_DEFINE("mms-addr");

/*
 * connman only configures internet contexts. An MMS context on its own
 * interface, or one left behind on a data call shared with an internet
 * context which went away, may have no address at all.
 */

#define MMS_ADDR_PREFIX_LEN (32)

struct mms_addr {
    int ref_count;
    char* netif;
    in_addr_t addr;
};

/* netif => MMSAddr */
static GHashTable* mms_netif_addrs = NULL;

typedef struct mms_addr_request {
    struct nlmsghdr hdr;
    struct ifaddrmsg ifa;
    char attrs[2 * RTA_SPACE(sizeof(in_addr_t))];
} MMSAddrRequest;

static
gboolean
mms_addr_netif_has_ipv4(
    const char* netif)
{
    gboolean has_addr = FALSE;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (fd >= 0) {
        struct ifreq ifr;

        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, netif, IFNAMSIZ - 1);
        has_addr = (ioctl(fd, SIOCGIFADDR, &ifr) == 0);
        close(fd);
    }
    return has_addr;
}

static
void
mms_addr_request_add_attr(
    MMSAddrRequest* req,
    unsigned short type,
    in_addr_t addr)
{
    struct rtattr* rta = (struct rtattr*)
        (((char*) &req->hdr) + NLMSG_ALIGN(req->hdr.nlmsg_len));

    rta->rta_type = type;
    rta->rta_len = RTA_LENGTH(sizeof(addr));
    memcpy(RTA_DATA(rta), &addr, sizeof(addr));
    req->hdr.nlmsg_len = NLMSG_ALIGN(req->hdr.nlmsg_len) + rta->rta_len;
}

/* Returns 0 on success, otherwise the errno value */
static
int
mms_addr_netlink_wait_ack(
    int fd)
{
    char buf[1024];
    ssize_t len = recv(fd, buf, sizeof(buf), 0);
    struct nlmsghdr* hdr = (struct nlmsghdr*) buf;

    if (len < 0) {
        return errno;
    }
    for (; NLMSG_OK(hdr, len); hdr = NLMSG_NEXT(hdr, len)) {
        if (hdr->nlmsg_type == NLMSG_ERROR) {
            const struct nlmsgerr* err = NLMSG_DATA(hdr);

            return -err->error;
        }
    }
    return EPROTO;
}

/* Returns 0 on success, otherwise the errno value */
static
int
mms_addr_configure(
    int op,
    const char* netif,
    in_addr_t addr)
{
    int err;
    int fd;
    MMSAddrRequest req;
    const unsigned int index = if_nametoindex(netif);

    if (!index) {
        return errno;
    }

    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) {
        return errno;
    }

    memset(&req, 0, sizeof(req));
    req.hdr.nlmsg_len = NLMSG_LENGTH(sizeof(req.ifa));
    req.hdr.nlmsg_type = op;
    req.hdr.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    if (op == RTM_NEWADDR) {
        req.hdr.nlmsg_flags |= NLM_F_CREATE | NLM_F_EXCL;
    }
    req.ifa.ifa_family = AF_INET;
    req.ifa.ifa_prefixlen = MMS_ADDR_PREFIX_LEN;
    req.ifa.ifa_scope = RT_SCOPE_UNIVERSE;
    req.ifa.ifa_index = index;
    mms_addr_request_add_attr(&req, IFA_LOCAL, addr);
    mms_addr_request_add_attr(&req, IFA_ADDRESS, addr);

    if (send(fd, &req, req.hdr.nlmsg_len, 0) < 0) {
        err = errno;
    } else {
        err = mms_addr_netlink_wait_ack(fd);
    }
    close(fd);
    return err;
}

static
void
mms_addr_destroy(
    MMSAddr* self)
{
    char str[INET_ADDRSTRLEN];
    const int err = mms_addr_configure(RTM_DELADDR, self->netif, self->addr);

    inet_ntop(AF_INET, &self->addr, str, sizeof(str));
    if (err) {
        GWARN("Failed to remove %s from %s: %s", str, self->netif,
            strerror(err));
    } else {
        GDEBUG("Removed %s from %s", str, self->netif);
    }

    g_hash_table_remove(mms_netif_addrs, self->netif);
    if (!g_hash_table_size(mms_netif_addrs)) {
        g_hash_table_unref(mms_netif_addrs);
        mms_netif_addrs = NULL;
    }

    g_free(self->netif);
    g_free(self);
}

MMSAddr*
mms_addr_new(
    const char* netif,
    const char* addr)
{
    MMSAddr* self;
    in_addr_t in;
    char str[INET_ADDRSTRLEN];
    int err;

    if (!netif || !netif[0] || !addr || !addr[0]) {
        return NULL;
    }

    /* Another transfer has already added it */
    self = mms_netif_addrs ? g_hash_table_lookup(mms_netif_addrs, netif) :
        NULL;
    if (self) {
        return mms_addr_ref(self);
    }

    if (mms_addr_netif_has_ipv4(netif)) {
        return NULL;
    }

    in = inet_addr(addr);
    if (in == INADDR_NONE) {
        GWARN("Invalid MMS address %s", addr);
        return NULL;
    }

    inet_ntop(AF_INET, &in, str, sizeof(str));
    err = mms_addr_configure(RTM_NEWADDR, netif, in);
    if (err) {
        GWARN("Failed to add %s to %s: %s", str, netif, strerror(err));
        return NULL;
    }
    GDEBUG("Added %s to %s", str, netif);

    self = g_new0(MMSAddr, 1);
    self->ref_count = 1;
    self->netif = g_strdup(netif);
    self->addr = in;

    if (!mms_netif_addrs) {
        mms_netif_addrs = g_hash_table_new(g_str_hash, g_str_equal);
    }
    g_hash_table_insert(mms_netif_addrs, self->netif, self);
    return self;
}

MMSAddr*
mms_addr_ref(
    MMSAddr* self)
{
    if (self) {
        self->ref_count++;
    }
    return self;
}

void
mms_addr_unref(
    MMSAddr* self)
{
    if (self && !--(self->ref_count)) {
        mms_addr_destroy(self);
    }
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
