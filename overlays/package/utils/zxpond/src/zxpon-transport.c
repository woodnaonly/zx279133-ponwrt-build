/* SPDX-License-Identifier: GPL-2.0-only */
#include <errno.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "zxpon.h"
#include "zxpon-transport.h"

static int receive_kernel(int fd, void *buffer, size_t capacity, unsigned int sequence)
{
	struct sockaddr_nl peer = {0};
	socklen_t size = sizeof(peer);
	struct nlmsghdr *message = buffer;
	int length = recvfrom(fd, buffer, capacity, 0, (struct sockaddr *)&peer, &size);
	if (length < 0) return -errno;
	if (size < sizeof(peer) || peer.nl_family != AF_NETLINK || peer.nl_pid ||
	    (size_t)length > capacity || length < (int)NLMSG_HDRLEN || message->nlmsg_len < NLMSG_HDRLEN ||
	    message->nlmsg_len > (unsigned int)length || message->nlmsg_seq != sequence) return -EPROTO;
	return (int)message->nlmsg_len;
}

static int zx_genl_exchange(unsigned int command, const void *attributes, size_t length,
			    unsigned char *reply_buf, size_t reply_cap, int *reply_len)
{
	struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
	struct timeval timeout = {.tv_sec = 2};
	union {
		struct nlmsghdr align;
		unsigned char bytes[4096];
	} reply;
	struct {
		struct nlmsghdr nh;
		struct genlmsghdr gh;
		unsigned char attr[2048];
	} request = {0};
	struct nlattr *attribute;
	struct nlmsghdr *message = &reply.align;
	uint16_t family = 0;
	int fd, received, remaining, result = -ENOENT;
	if (length > sizeof(request.attr)) return -EMSGSIZE;
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (fd < 0) return -errno;
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) { result = -errno; goto done; }
	request.nh.nlmsg_type = GENL_ID_CTRL;
	request.nh.nlmsg_flags = NLM_F_REQUEST;
	request.nh.nlmsg_seq = 1;
	request.gh.cmd = CTRL_CMD_GETFAMILY;
	request.gh.version = 1;
	attribute = (struct nlattr *)request.attr;
	attribute->nla_type = CTRL_ATTR_FAMILY_NAME;
	attribute->nla_len = NLA_HDRLEN + sizeof("zxpon");
	memcpy(request.attr + NLA_HDRLEN, "zxpon", sizeof("zxpon"));
	request.nh.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN) + NLA_ALIGN(attribute->nla_len);
	if (sendto(fd, &request, request.nh.nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) < 0) { result = -errno; goto done; }
	received = receive_kernel(fd, reply.bytes, sizeof(reply), 1);
	if (received < 0) { result = received; goto done; }
	if (message->nlmsg_type == NLMSG_ERROR || received < (int)NLMSG_LENGTH(GENL_HDRLEN)) goto done;
	remaining = received - (int)NLMSG_LENGTH(GENL_HDRLEN);
	attribute = (struct nlattr *)(reply.bytes + NLMSG_LENGTH(GENL_HDRLEN));
	while (remaining >= (int)NLA_HDRLEN && attribute->nla_len >= NLA_HDRLEN && attribute->nla_len <= remaining) {
		if (attribute->nla_type == CTRL_ATTR_FAMILY_ID && attribute->nla_len == NLA_HDRLEN + sizeof(family)) {
			memcpy(&family, (char *)attribute + NLA_HDRLEN, sizeof(family));
			break;
		}
		remaining -= NLA_ALIGN(attribute->nla_len);
		attribute = (struct nlattr *)((char *)attribute + NLA_ALIGN(attribute->nla_len));
	}
	if (!family) goto done;
	memset(&request, 0, sizeof(request));
	request.nh.nlmsg_type = family;
	request.nh.nlmsg_flags = NLM_F_REQUEST | (reply_buf ? 0 : NLM_F_ACK);
	request.nh.nlmsg_seq = 2;
	request.gh.cmd = command;
	request.gh.version = 1;
	request.nh.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN) + (unsigned int)length;
	if (length) memcpy(request.attr, attributes, length);
	if (sendto(fd, &request, request.nh.nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) < 0) { result = -errno; goto done; }
	received = receive_kernel(fd, reply.bytes, sizeof(reply), 2);
	if (received < 0) { result = received; goto done; }
	if (message->nlmsg_type == NLMSG_ERROR) {
		if (received < (int)NLMSG_LENGTH(sizeof(struct nlmsgerr)))
			result = -EPROTO;
		else
			result = ((struct nlmsgerr *)NLMSG_DATA(message))->error;
	} else if (reply_buf) {
		if ((size_t)received > reply_cap)
			result = -EMSGSIZE;
		else {
			memcpy(reply_buf, reply.bytes, (size_t)received);
			if (reply_len) *reply_len = received;
			result = 0;
		}
	} else {
		result = -EPROTO;
	}
done:
	memset(&request, 0, sizeof(request));
	close(fd);
	return result;
}

int zx_genl_command(unsigned int command, const void *attributes, size_t length)
{
	return zx_genl_exchange(command, attributes, length, NULL, 0, NULL);
}

int zx_transport_set_mode(uint8_t mode)
{
	struct {
		struct nlattr attr;
		uint8_t mode;
		uint8_t pad[3];
	} request = {0};

	if (mode >= ZXPON_MODE_MAX)
		return -EINVAL;
	request.attr.nla_type = ZXPON_A_MODE;
	request.attr.nla_len = NLA_HDRLEN + sizeof(request.mode);
	request.mode = mode;
	return zx_genl_command(ZXPON_CMD_SET_MODE, &request, NLA_ALIGN(request.attr.nla_len));
}

int zx_transport_get_caps(uint8_t *configured_mode, uint8_t *active_mode,
			  uint32_t *chip_caps, uint32_t *bosa_caps)
{
	unsigned char reply[4096];
	struct nlattr *attr;
	int rlen = 0, remaining, ret;

	ret = zx_genl_exchange(ZXPON_CMD_GET_CAPS, NULL, 0, reply, sizeof(reply), &rlen);
	if (ret) return ret;
	if (rlen < (int)NLMSG_LENGTH(GENL_HDRLEN)) return -EPROTO;

	remaining = rlen - (int)NLMSG_LENGTH(GENL_HDRLEN);
	attr = (struct nlattr *)(reply + NLMSG_LENGTH(GENL_HDRLEN));
	while (remaining >= (int)NLA_HDRLEN && attr->nla_len >= NLA_HDRLEN && attr->nla_len <= remaining) {
		const unsigned char *payload = (const unsigned char *)attr + NLA_HDRLEN;
		size_t plen = (size_t)attr->nla_len - NLA_HDRLEN;
		if (attr->nla_type == ZXPON_A_MODE && plen == 1 && configured_mode)
			*configured_mode = payload[0];
		else if (attr->nla_type == ZXPON_A_ACTIVE_MODE && plen == 1 && active_mode)
			*active_mode = payload[0];
		else if (attr->nla_type == ZXPON_A_CHIP_CAPS && plen == 4 && chip_caps)
			memcpy(chip_caps, payload, 4);
		else if (attr->nla_type == ZXPON_A_BOSA_CAPS && plen == 4 && bosa_caps)
			memcpy(bosa_caps, payload, 4);
		remaining -= NLA_ALIGN(attr->nla_len);
		attr = (struct nlattr *)((unsigned char *)attr + NLA_ALIGN(attr->nla_len));
	}
	return 0;
}

int zx_transport_send(const uint8_t *frame, size_t length)
{
	unsigned char request[NLA_HDRLEN + ZXPON_OMCI_EXT_MAX_LEN + 4];
	struct nlattr *attribute = (struct nlattr *)request;

	if (!frame) return -EMSGSIZE;
	if (length == ZXPON_OMCI_LEN && frame[3] == 0x0a) {
		if ((frame[2] & 0xc0) || frame[40] || frame[41] || frame[42] || frame[43] != 0x28)
			return -EBADMSG;
		memset(request, 0, NLA_HDRLEN + ZXPON_OMCI_LEN);
		attribute->nla_type = ZXPON_A_OMCI_FRAME;
		attribute->nla_len = NLA_HDRLEN + ZXPON_OMCI_LEN;
		memcpy(request + NLA_HDRLEN, frame, ZXPON_OMCI_LEN);
		return zx_genl_command(ZXPON_CMD_OMCI_TX, request, NLA_ALIGN(attribute->nla_len));
	}
	if (length >= ZXPON_OMCI_EXT_MIN_LEN && length <= ZXPON_OMCI_EXT_MAX_LEN && frame[3] == 0x0b) {
		uint16_t declared = (uint16_t)(((uint16_t)frame[8] << 8) | frame[9]);
		if ((frame[2] & 0xc0) || (size_t)declared + 14 != length)
			return -EBADMSG;
		memset(request, 0, NLA_ALIGN(NLA_HDRLEN + length));
		attribute->nla_type = ZXPON_A_OMCI_EXT_FRAME;
		attribute->nla_len = (uint16_t)(NLA_HDRLEN + length);
		memcpy(request + NLA_HDRLEN, frame, length);
		return zx_genl_command(ZXPON_CMD_OMCI_TX, request, NLA_ALIGN(attribute->nla_len));
	}
	return (length == ZXPON_OMCI_LEN) ? -EBADMSG : -EMSGSIZE;
}

int zx_transport_send_oam(const uint8_t *frame, size_t length)
{
	static const uint8_t slow_proto_dst[6] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x02 };
	unsigned char request[NLA_HDRLEN + ZXPON_OAM_MAX_LEN + 4];
	struct nlattr *attribute = (struct nlattr *)request;

	if (!frame) return -EMSGSIZE;
	if (length < ZXPON_OAM_MIN_LEN || length > ZXPON_OAM_MAX_LEN)
		return -EMSGSIZE;
	if (memcmp(frame, slow_proto_dst, sizeof(slow_proto_dst)) != 0 ||
	    frame[12] != 0x88 || frame[13] != 0x09 || frame[14] != 0x03)
		return -EBADMSG;

	memset(request, 0, NLA_ALIGN(NLA_HDRLEN + length));
	attribute->nla_type = ZXPON_A_OAM_FRAME;
	attribute->nla_len = (uint16_t)(NLA_HDRLEN + length);
	memcpy(request + NLA_HDRLEN, frame, length);
	return zx_genl_command(ZXPON_CMD_OAM_TX, request, NLA_ALIGN(attribute->nla_len));
}
