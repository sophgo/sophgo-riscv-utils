/*
 * pcie-topo: collect PCIe topology on the host and report it to the BMC.
 *
 * Task 2: binary topology serializer + embedded selftest.
 * Sysfs collection and IPMI send land in later tasks.
 *
 * Binary layout (design doc "PCIe拓扑显示-设计方案.md" section 3):
 *   header: Magic 'P' 'T' (0x50 0x54), Version 0x01
 *   root_bus record:  7B formatted (Type/Length=7/Parent/Domain/Bus)
 *   pci_device record: 16B formatted (Type/Length=0x10/Parent/Domain/Bus/
 *     DevFn/Kind/Vendor/Device/LSpeed/LWidth/SlotString#)
 *   each record is followed by its string set: each string NUL-terminated,
 *   plus an extra set-terminating NUL; every set ends in double 00, and an
 *   empty set is exactly two 00 bytes (parser resync invariant).
 * All multi-byte fields are little-endian.
 */

#define _GNU_SOURCE  /* PATH_MAX, O_CLOEXEC, lstat under -std=c11 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <linux/ipmi.h>

#define MAGIC_0      0x50
#define MAGIC_1      0x54
#define VERSION      0x01
#define TYPE_ROOT_BUS 0x01
#define TYPE_PCI_DEV  0x02
#define ROOT_BUS_LEN  7   /* formatted area, from Type through Bus */
#define PCI_DEV_LEN   16  /* formatted area, from Type through Slot String # */
#define MAX_TOTAL     65535

struct topo_rec {
	uint8_t type;    /* 0x01 root_bus / 0x02 pci_device */
	uint16_t parent; /* 0-based parent index; 0xFFFF = none */
	uint16_t domain;
	uint8_t bus, devfn, kind;
	uint16_t vendor, device;
	uint8_t lspeed, lwidth;
	char slot[64];
	uint8_t nslot;   /* 0 = no slot string */
};

/* Bounded length: slot may be non-terminated if a caller fills all 64 bytes. */
static size_t slot_len(const struct topo_rec *r)
{
	size_t l = 0;

	while (l < sizeof(r->slot) && r->slot[l] != '\0')
		l++;
	return l;
}

static size_t rec_strset_len(const struct topo_rec *r)
{
	/* string + its NUL + set-terminating NUL; empty set = double 00 */
	if (r->nslot != 0)
		return slot_len(r) + 2;
	return 2;
}

int collect(const char *sysfs_root, struct topo_rec *recs, int cap, int *n);

int serialize(const struct topo_rec *recs, int n, uint8_t *out, size_t cap, size_t *len)
{
	uint8_t *p = out;
	size_t total = 3; /* table header */
	int i;

	if (out == NULL || len == NULL || n < 0 || (n > 0 && recs == NULL))
		return -EINVAL;

	for (i = 0; i < n; i++) {
		const struct topo_rec *r = &recs[i];

		if (r->type == TYPE_ROOT_BUS)
			total += ROOT_BUS_LEN;
		else if (r->type == TYPE_PCI_DEV)
			total += PCI_DEV_LEN;
		else
			return -EINVAL;
		total += rec_strset_len(r);
	}

	if (total > MAX_TOTAL || total > cap)
		return -EOVERFLOW;

	*p++ = MAGIC_0;
	*p++ = MAGIC_1;
	*p++ = VERSION;

	for (i = 0; i < n; i++) {
		const struct topo_rec *r = &recs[i];

		*p++ = r->type;
		*p++ = (r->type == TYPE_ROOT_BUS) ? ROOT_BUS_LEN : PCI_DEV_LEN;
		*p++ = r->parent & 0xFF;
		*p++ = (r->parent >> 8) & 0xFF;
		*p++ = r->domain & 0xFF;
		*p++ = (r->domain >> 8) & 0xFF;
		*p++ = r->bus;

		if (r->type == TYPE_PCI_DEV) {
			*p++ = r->devfn;
			*p++ = r->kind;
			*p++ = r->vendor & 0xFF;
			*p++ = (r->vendor >> 8) & 0xFF;
			*p++ = r->device & 0xFF;
			*p++ = (r->device >> 8) & 0xFF;
			*p++ = r->lspeed;
			*p++ = r->lwidth;
			*p++ = (r->nslot != 0) ? 1 : 0;
		}

		if (r->nslot != 0) {
			size_t l = slot_len(r);

			memcpy(p, r->slot, l);
			p += l;
			*p++ = 0x00; /* string NUL */
			*p++ = 0x00; /* set terminator */
		} else {
			*p++ = 0x00; /* empty string set = double 00 */
			*p++ = 0x00;
		}
	}

	*len = total;
	return 0;
}

/* sysfs collection. Degraded attribute reads are normal, not errors. */

#define MAX_ROOTS   64
#define MAX_CHILDREN 128
#define MAX_DEPTH   16
#define MAX_RECS    4096

struct collect_ctx {
	struct topo_rec *recs;
	int cap;
	int n;
};

struct pci_child {
	uint16_t domain;
	uint8_t bus, devfn;
	char name[16]; /* BDF directory name; path is rebuilt per child */
};

/* One sibling array per recursion depth; collection is single-threaded. */
static struct pci_child children[MAX_DEPTH][MAX_CHILDREN];

static int is_real_dir(const char *path)
{
	struct stat st;

	return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Parse a %04x:%02x:%02x.%1x device directory name, consuming it fully. */
static int parse_bdf(const char *name, unsigned *domain, unsigned *bus,
		     unsigned *dev, unsigned *func)
{
	int used = 0;

	if (sscanf(name, "%4x:%2x:%2x.%1x%n", domain, bus, dev, func, &used) != 4)
		return 0;
	return (size_t)used == strlen(name) && *dev < 32 && *func < 8;
}

static int read_attr(const char *dir, const char *attr, char *buf, size_t size)
{
	char path[PATH_MAX];
	ssize_t got;
	int fd;

	if (snprintf(path, sizeof(path), "%s/%s", dir, attr) >= (int)sizeof(path))
		return -1;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	got = read(fd, buf, size - 1);
	close(fd);
	if (got <= 0)
		return -1;
	buf[got] = '\0';
	return 0;
}

static uint16_t attr_u16(const char *dir, const char *attr)
{
	unsigned long value;
	char buf[32];

	if (read_attr(dir, attr, buf, sizeof(buf)) != 0)
		return 0;
	value = strtoul(buf, NULL, 16);
	return (uint16_t)(value & 0xffff);
}

static uint8_t attr_kind(const char *dir)
{
	unsigned long class_code = 0;
	unsigned long hi;
	char buf[32];

	if (read_attr(dir, "class", buf, sizeof(buf)) == 0)
		class_code = strtoul(buf, NULL, 16);
	hi = (class_code >> 8) & 0xffff;
	if (hi == 0x0600)
		return 0x01;
	if (hi == 0x0604 || hi == 0x0609)
		return 0x02;
	return 0x03;
}

static uint8_t attr_speed(const char *dir)
{
	static const char *const speeds[] = {
		"2.5 GT/s", "5.0 GT/s", "8.0 GT/s",
		"16.0 GT/s", "32.0 GT/s", "64.0 GT/s",
	};
	char buf[64];
	size_t i;

	if (read_attr(dir, "current_link_speed", buf, sizeof(buf)) != 0)
		return 0;
	for (i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) {
		if (strncmp(buf, speeds[i], strlen(speeds[i])) == 0)
			return i + 1;
	}
	return 0;
}

static uint8_t attr_width(const char *dir)
{
	unsigned long width;
	char buf[32];

	if (read_attr(dir, "current_link_width", buf, sizeof(buf)) != 0)
		return 0;
	width = strtoul(buf, NULL, 10);
	switch (width) {
	case 1:
	case 2:
	case 4:
	case 8:
	case 16:
	case 32:
		return width;
	default:
		return 0;
	}
}

static void attr_label(const char *dir, struct topo_rec *rec)
{
	char buf[256], *p = buf;
	size_t len;

	if (read_attr(dir, "label", buf, sizeof(buf)) != 0)
		return;
	len = strlen(buf);
	while (len > 0 && buf[len - 1] == '\n')
		buf[--len] = '\0';
	while (isspace((unsigned char)*p))
		p++;
	if (*p == '\0')
		return;
	strncpy(rec->slot, p, sizeof(rec->slot) - 1);
	rec->slot[sizeof(rec->slot) - 1] = '\0';
	rec->nslot = 1;
}

static void fill_device(const char *path, const struct pci_child *child,
			struct topo_rec *rec)
{
	memset(rec, 0, sizeof(*rec));
	rec->type = TYPE_PCI_DEV;
	rec->domain = child->domain;
	rec->bus = child->bus;
	rec->devfn = child->devfn;
	rec->kind = attr_kind(path);
	rec->vendor = attr_u16(path, "vendor");
	rec->device = attr_u16(path, "device");
	rec->lspeed = attr_speed(path);
	rec->lwidth = attr_width(path);
	attr_label(path, rec);
}

static int child_cmp(const void *a, const void *b)
{
	const struct pci_child *ca = a, *cb = b;

	if (ca->domain != cb->domain)
		return (int)ca->domain - (int)cb->domain;
	if (ca->bus != cb->bus)
		return (int)ca->bus - (int)cb->bus;
	return (int)ca->devfn - (int)cb->devfn;
}

/* Emit a parent before recursing: DFS pre-order with BDF-sorted siblings. */
static int walk_children(const char *dir, uint16_t parent, int depth,
			 struct collect_ctx *ctx)
{
	struct pci_child *kids = children[depth];
	char path[PATH_MAX];
	struct dirent *ent;
	unsigned domain, bus, dev, func;
	int count = 0, ret;
	DIR *dp;
	int i;

	dp = opendir(dir);
	if (!dp)
		return -errno;
	while ((ent = readdir(dp)) != NULL) {
		if (!parse_bdf(ent->d_name, &domain, &bus, &dev, &func))
			continue;
		if (snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >=
		    (int)sizeof(path))
			continue;
		if (!is_real_dir(path))
			continue;
		if (count == MAX_CHILDREN) {
			closedir(dp);
			return -EOVERFLOW;
		}
		kids[count].domain = domain;
		kids[count].bus = bus;
		kids[count].devfn = (dev << 3) | func;
		strcpy(kids[count].name, ent->d_name);
		count++;
	}
	closedir(dp);
	qsort(kids, count, sizeof(kids[0]), child_cmp);

	for (i = 0; i < count; i++) {
		uint16_t self;

		if (ctx->n == ctx->cap)
			return -EOVERFLOW;
		if (snprintf(path, sizeof(path), "%s/%s", dir, kids[i].name) >=
		    (int)sizeof(path))
			return -ENAMETOOLONG;
		self = ctx->n++;
		fill_device(path, &kids[i], &ctx->recs[self]);
		ctx->recs[self].parent = parent;
		if (depth + 1 == MAX_DEPTH)
			return -EOVERFLOW;
		ret = walk_children(path, self, depth + 1, ctx);
		if (ret != 0)
			return ret;
	}
	return 0;
}

int collect(const char *sysfs_root, struct topo_rec *recs, int cap, int *n)
{
	struct root_id { uint16_t domain; uint8_t bus; } roots[MAX_ROOTS];
	char dir[PATH_MAX], path[PATH_MAX];
	struct collect_ctx ctx;
	struct dirent *ent;
	unsigned domain, bus;
	int count = 0, ret, used;
	DIR *dp;
	int i;

	if (sysfs_root == NULL || n == NULL || cap < 0 || (cap > 0 && recs == NULL))
		return -EINVAL;
	ctx.recs = recs;
	ctx.cap = cap;
	ctx.n = 0;

	if (snprintf(dir, sizeof(dir), "%s/devices", sysfs_root) >= (int)sizeof(dir))
		return -ENAMETOOLONG;
	dp = opendir(dir);
	if (!dp)
		return -errno;
	while ((ent = readdir(dp)) != NULL) {
		if (strncmp(ent->d_name, "pci", 3) != 0)
			continue;
		/* real sysfs names root buses exactly pci%04x:%02x (10 chars) */
		if (strlen(ent->d_name) != 10)
			continue;
		if (sscanf(ent->d_name + 3, "%4x:%2x%n", &domain, &bus, &used) != 2)
			continue;
		if (used != 7 || domain > 0xffff || bus > 0xff)
			continue;
		if (snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >=
		    (int)sizeof(path))
			continue;
		if (!is_real_dir(path))
			continue;
		if (count == MAX_ROOTS) {
			closedir(dp);
			return -EOVERFLOW;
		}
		roots[count].domain = domain;
		roots[count].bus = bus;
		count++;
	}
	closedir(dp);

	/* Root buses are ordered first, by (domain,bus), with global indices. */
	for (i = 0; i < count; i++) {
		int j;

		for (j = i + 1; j < count; j++) {
			if (roots[j].domain < roots[i].domain ||
			    (roots[j].domain == roots[i].domain && roots[j].bus < roots[i].bus)) {
				struct root_id tmp = roots[i];

				roots[i] = roots[j];
				roots[j] = tmp;
			}
		}
		if (ctx.n == ctx.cap)
			return -EOVERFLOW;
		memset(&ctx.recs[ctx.n], 0, sizeof(ctx.recs[ctx.n]));
		ctx.recs[ctx.n].type = TYPE_ROOT_BUS;
		ctx.recs[ctx.n].parent = 0xFFFF;
		ctx.recs[ctx.n].domain = roots[i].domain;
		ctx.recs[ctx.n].bus = roots[i].bus;
		ctx.n++;
	}
	for (i = 0; i < count; i++) {
		ret = snprintf(dir, sizeof(dir), "%s/devices/pci%04x:%02x",
			       sysfs_root, roots[i].domain, roots[i].bus);
		if (ret >= (int)sizeof(dir))
			return -ENAMETOOLONG;
		ret = walk_children(dir, i, 0, &ctx);
		if (ret != 0)
			return ret;
	}
	*n = ctx.n;
	return 0;
}

/*
 * IPMI transport: the serialized table is delivered to the BMC over KCS
 * as OEM netfn 0x30 / cmd 0x54 requests. Each request carries
 * [total_len u16 LE][offset u16 LE][len u8][payload]; a payload slice is
 * at most MAX_CHUNK bytes (5B header + 200B payload = 205B per request).
 */
#define IPMI_DEVICE "/dev/ipmi0"
#define IPMI_NETFN  0x30
#define IPMI_CMD    0x54
#define MAX_CHUNK   200
#define IPMI_POLL_MS 2000

struct ipmi_chunk_req {
	uint16_t total_len;
	uint16_t offset;
	uint8_t len;
	size_t data_len;
	uint8_t data[5 + MAX_CHUNK];
};

/*
 * Pure chunking helper: build the wire request for the slice of buf
 * starting at offset. Returns 1 with *ch filled, 0 once the whole buffer
 * has been covered, or -EINVAL for bad arguments (len > MAX_TOTAL does
 * not fit the u16 total_len header field). No device I/O happens here.
 */
int ipmi_next_chunk(const uint8_t *buf, size_t len, size_t offset,
		    struct ipmi_chunk_req *ch)
{
	size_t n;

	if (ch == NULL || len > MAX_TOTAL || (offset < len && buf == NULL))
		return -EINVAL;
	if (offset >= len)
		return 0;
	n = len - offset;
	if (n > MAX_CHUNK)
		n = MAX_CHUNK;
	ch->total_len = (uint16_t)len;
	ch->offset = (uint16_t)offset;
	ch->len = (uint8_t)n;
	ch->data[0] = len & 0xff;
	ch->data[1] = (len >> 8) & 0xff;
	ch->data[2] = offset & 0xff;
	ch->data[3] = (offset >> 8) & 0xff;
	ch->data[4] = n;
	memcpy(ch->data + 5, buf + offset, n);
	ch->data_len = 5 + n;
	return 1;
}

/*
 * Repetitive failure logging: a missing /dev/ipmi0 or a hosed KCS link
 * would otherwise print the same error every 5s forever. The first three
 * consecutive failures with the same cause are logged in detail, after
 * that one line per ten rounds. Success or a changed cause resets it.
 */
static unsigned ipmi_fail_streak;
static int ipmi_fail_cause;

static int ipmi_log_gate(int cause)
{
	if (cause != ipmi_fail_cause) {
		ipmi_fail_cause = cause;
		ipmi_fail_streak = 0;
	}
	ipmi_fail_streak++;
	return ipmi_fail_streak <= 3 || (ipmi_fail_streak - 3) % 10 == 0;
}

/*
 * Send one chunk and verify the BMC completion code.
 *
 * Verified SG2042 kernel requirements:
 *  - req.addr must point at ipmi_system_interface_addr{addr_type=0x0c,
 *    channel=0xf, lun=0} with addr_len=8; NULL/0 yields -EINVAL in
 *    ipmi_validate_addr (handle_send_req copies the address first).
 *  - after IPMICTL_SEND_COMMAND, wait poll(POLLIN, 2000 ms) and read the
 *    reply with IPMICTL_RECEIVE_MSG_TRUNC; a bare read() does not work.
 *  - the first reply data byte is the completion code.
 * Async events share the receive queue with our response, so requests get
 * a round-scoped msgid and non-matching replies are drained until the
 * 2000 ms deadline expires.
 * All failures abort the round; only the log taxonomy differs:
 * ioctl -1 (e.g. ENODEV, interface not ready), timeout, kernel-synthesized
 * CC 0xff (KCS hosed, ipmi_si_intf.c), or a BMC protocol CC (0xC1 etc).
 */
static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int ipmi_send_chunk(int fd, const struct ipmi_chunk_req *ch, long msgid)
{
	struct ipmi_system_interface_addr addr;
	struct ipmi_recv rsp;
	struct ipmi_req req;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	unsigned char raddr[IPMI_MAX_ADDR_SIZE];
	uint8_t rdata[64];
	uint8_t cc;
	int64_t deadline;
	int rc;

	memset(&addr, 0, sizeof(addr));
	addr.addr_type = IPMI_SYSTEM_INTERFACE_ADDR_TYPE;
	addr.channel = 0xF;
	addr.lun = 0;
	memset(&req, 0, sizeof(req));
	req.addr = (unsigned char *)&addr;
	req.addr_len = sizeof(addr);
	req.msgid = msgid;
	req.msg.netfn = IPMI_NETFN;
	req.msg.cmd = IPMI_CMD;
	req.msg.data = (unsigned char *)ch->data;
	req.msg.data_len = ch->data_len;

	if (ioctl(fd, IPMICTL_SEND_COMMAND, &req) < 0) {
		rc = -errno;
		if (ipmi_log_gate(rc))
			fprintf(stderr, "ipmi: offset %u: SEND_COMMAND ioctl: %s\n",
				ch->offset, strerror(errno));
		return rc;
	}
	deadline = now_ms() + IPMI_POLL_MS;
	for (;;) {
		int64_t left = deadline - now_ms();

		if (left <= 0) {
			if (ipmi_log_gate(-ETIMEDOUT))
				fprintf(stderr, "ipmi: offset %u: response timeout "
					"(%d ms)\n", ch->offset, IPMI_POLL_MS);
			return -ETIMEDOUT;
		}
		pfd.revents = 0;
		rc = poll(&pfd, 1, (int)left);
		if (rc < 0) {
			rc = -errno;
			if (ipmi_log_gate(rc))
				fprintf(stderr, "ipmi: offset %u: poll: %s\n",
					ch->offset, strerror(errno));
			return rc;
		}
		if (rc == 0)
			continue; /* deadline re-check above */
		memset(&rsp, 0, sizeof(rsp));
		rsp.addr = raddr;
		rsp.addr_len = sizeof(raddr);
		rsp.msg.data = rdata;
		rsp.msg.data_len = sizeof(rdata);
		if (ioctl(fd, IPMICTL_RECEIVE_MSG_TRUNC, &rsp) < 0) {
			if (errno == EAGAIN)
				continue; /* drained early, wait again */
			rc = -errno;
			if (ipmi_log_gate(rc))
				fprintf(stderr, "ipmi: offset %u: RECEIVE_MSG ioctl: %s\n",
					ch->offset, strerror(errno));
			return rc;
		}
		if (rsp.recv_type != IPMI_RESPONSE_RECV_TYPE || rsp.msgid != msgid)
			continue; /* async event or other message: not ours */
		if (rsp.msg.data_len < 1) {
			if (ipmi_log_gate(-EPROTO))
				fprintf(stderr, "ipmi: offset %u: empty response\n",
					ch->offset);
			return -EPROTO;
		}
		break;
	}
	cc = rdata[0];
	if (cc != 0) {
		if (ipmi_log_gate(cc)) {
			if (cc == IPMI_UNKNOWN_ERR_COMPLETION_CODE)
				fprintf(stderr, "ipmi: offset %u: kernel CC 0xff "
					"(KCS interface hosed)\n", ch->offset);
			else
				fprintf(stderr, "ipmi: offset %u: BMC completion code "
					"0x%02x\n", ch->offset, cc);
		}
		return -EIO;
	}
	return 0;
}

/*
 * Send the whole serialized table. Returns 0 on success, a negative
 * error code otherwise (already logged, rate-limited); the caller skips
 * the round and retries next tick.
 */
int ipmi_send_all(const uint8_t *buf, size_t len)
{
	static long next_msgid = 1;
	struct ipmi_chunk_req ch;
	size_t offset = 0;
	long msgid = next_msgid++;
	int fd, ret = 0, rc = 0;

	fd = open(IPMI_DEVICE, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		rc = -errno;
		if (ipmi_log_gate(rc))
			fprintf(stderr, "ipmi: open %s: %s\n", IPMI_DEVICE,
				strerror(errno));
		return rc;
	}
	while ((ret = ipmi_next_chunk(buf, len, offset, &ch)) == 1) {
		rc = ipmi_send_chunk(fd, &ch, msgid);
		if (rc != 0)
			break;
		offset = ch.offset + ch.len;
	}
	if (rc == 0 && ret < 0)
		rc = ret;
	if (rc == 0) {
		ipmi_fail_streak = 0;
		ipmi_fail_cause = 0;
	}
	close(fd);
	return rc;
}

/*
 * Daemon success rounds must not fill the journal every 5s. Log the first
 * success of a streak (including failure->success) and once per hour;
 * one-shot and dump output stays unconditional.
 */
#define SUCCESS_LOG_ROUNDS 720
static int log_success_round(unsigned streak)
{
	return streak == 1 || (streak != 0 && streak % SUCCESS_LOG_ROUNDS == 0);
}

#include "tests.h"

/*
 * One collection round: collect -> serialize -> optional dump -> optional
 * IPMI send. Returns 0 on success; on failure the cause is logged (send
 * errors are logged inside ipmi_send_all, rate-limited) and the caller
 * decides whether to exit (one-shot) or skip the round (daemon).
 * log_summary=0 (daemon) suppresses the per-round summary; the caller
 * chooses which rounds log via log_success_round().
 */
static int run_round(const char *sysfs_root, const char *dump_file, int send,
		     int log_summary)
{
	static struct topo_rec recs[MAX_RECS];
	static uint8_t packet[MAX_TOTAL];
	FILE *fp;
	size_t len = 0;
	int n = 0;
	int ret;

	ret = collect(sysfs_root, recs, MAX_RECS, &n);
	if (ret != 0) {
		fprintf(stderr, "collect %s: %s\n", sysfs_root, strerror(-ret));
		return ret;
	}
	ret = serialize(recs, n, packet, sizeof(packet), &len);
	if (ret != 0) {
		fprintf(stderr, "serialize: %s\n", strerror(-ret));
		return ret;
	}
	if (dump_file != NULL) {
		fp = fopen(dump_file, "wb");
		if (fp == NULL) {
			fprintf(stderr, "%s: %s\n", dump_file, strerror(errno));
			return -errno;
		}
		if (fwrite(packet, 1, len, fp) != len || fclose(fp) != 0) {
			fprintf(stderr, "%s: write failed\n", dump_file);
			return -EIO;
		}
	}
	if (log_summary) {
		printf("pcie-topo: %d records, %zu bytes\n", n, len);
		fflush(stdout); /* journald stdout is a pipe: no line buffering */
	}
	/* Summary is printed before the send so a failing --once still shows
	 * the collected topology size for diagnosis. */
	if (send)
		return ipmi_send_all(packet, len);
	return 0;
}

#define ROUND_INTERVAL_SEC 5

int main(int argc, char **argv)
{
	const char *sysfs_root = "/sys", *dump_file = NULL;
	int once = 0;
	unsigned success_streak = 0;
	int i;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--selftest") == 0) {
			if (selftest_serialize() != 0)
				return 1;
			if (test_collect_fixture() != 0)
				return 1;
			if (test_collect_records() != 0)
				return 1;
			if (test_ipmi_chunking() != 0)
				return 1;
			return test_log_throttle();
		} else if (strcmp(argv[i], "--sysfs") == 0 && i + 1 < argc) {
			sysfs_root = argv[++i];
		} else if (strcmp(argv[i], "--dump") == 0 && i + 1 < argc) {
			dump_file = argv[++i];
		} else if (strcmp(argv[i], "--once") == 0) {
			once = 1;
		} else {
			fprintf(stderr,
				"usage: %s [--selftest] [--sysfs DIR] [--dump FILE] [--once]\n",
				argv[0]);
			return 2;
		}
	}
	/* --once sends one round; --dump only writes the packet, no send. */
	if (once || dump_file != NULL)
		return run_round(sysfs_root, dump_file, dump_file == NULL, 1) != 0;

	/* Daemon mode: report every 5s; failures skip the round, never exit.
	 * Predict the next streak to decide whether this round's summary is
	 * logged (state change or hourly heartbeat). */
	for (;;) {
		unsigned next_streak = success_streak + 1; /* ~680y to wrap */

		if (run_round(sysfs_root, NULL, 1,
			      log_success_round(next_streak)) == 0)
			success_streak = next_streak;
		else
			success_streak = 0;
		sleep(ROUND_INTERVAL_SEC);
	}
}
