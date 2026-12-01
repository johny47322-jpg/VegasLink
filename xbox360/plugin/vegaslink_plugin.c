/*
 * vegaslink_plugin.c - the VegasLink crossplay host, a DashLaunch plugin for an
 * RGH/JTAG Xbox 360 running Rainbow Six Vegas (title 555307D6).
 *
 * The console hosts a System Link match as usual. PCs running VegasLink join
 * it over the internet through the relay (crossplay/README.md): each PC
 * is a "virtual peer" at a made-up address (198.18.0.x) that this plugin
 * carries to and from the relay, wrapped in the relay's header.
 *
 * What it hooks in the title (its import thunks into xam.xex):
 *   bind, sendto, recvfrom, select           the game's sockets
 *   XNetXnAddrToInAddr, XNetInAddrToXnAddr,  System Link's secure addresses:
 *   XNetConnect, XNetGetConnectStatus,       a PC's XNADDR (abEnet 02:56:<token>)
 *   XNetUnregisterInAddr                     becomes its virtual address
 *
 * Its own socket to the relay is XAM's, as a system app's (XNCALLER_SYSAPP), so
 * it isn't one of the game's and isn't hooked.
 *
 * Files, in Hdd:\vegaslink\ (\Device\Harddisk0\Partition1\vegaslink):
 *   relay.txt   the relay, A.B.C.D:PORT or NAME:PORT (required; a name is looked up, again every 5 min)
 *   key.txt     the shared passphrase (bridge key)   (required)
 *   secret.txt  the relay's --host-secret            (optional)
 *   vegaslink.log  written by the plugin
 *
 * Built with xenosworks/xsdk's toolchain (GCC, the console's calling
 * convention), soft-float, no VMX: see Makefile.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "xsdk/kernel.h"
#include "xsdk/plugin.h"

#include "../../crossplay/console/xbx_host.h"
#include "../../crossplay/console/xbx_filter.h"

#define VEGAS_TITLE_ID 0x555307D6u
#define DIR_PATH "\\Device\\Harddisk0\\Partition1\\vegaslink\\"
#define LOG_PATH DIR_PATH "vegaslink.log"

/* 198.18.0.1 and up: the benchmarking block, never a real LAN peer. */
#define VADDR_BASE 0xC6120001u
#define MAX_PEERS 15
/* The marker a VegasLink PC puts in its XNADDR's abEnet: 02 56 ('V'), then its
 * bridge token (big-endian); port/runtime/net.cpp. */
#define MAC_MARK0 0x02
#define MAC_MARK1 0x56

enum {
	XNCALLER_SYSAPP = 2,
	X_AF_INET = 2,
	X_SOCK_DGRAM = 2,
	X_IPPROTO_UDP = 17,
	X_SOL_SOCKET = 0xFFFF,
	X_SO_MARKINSECURE = 0x5801,
	X_SO_BROADCAST = 0x0020,
	X_FIONBIO = (int32_t)0x8004667E,
	XNET_CONNECT_STATUS_CONNECTED = 2,
	ORD_BIND = 0x00B,
	ORD_SELECT = 0x00F,
	ORD_RECVFROM = 0x014,
	ORD_SENDTO = 0x018,
	ORD_WSASTARTUPEX = 0x024,
	ORD_XNADDR_TO_INADDR = 0x039,
	ORD_INADDR_TO_XNADDR = 0x03C,
	ORD_UNREGISTER_INADDR = 0x03F,
	ORD_XNET_CONNECT = 0x041,
	ORD_CONNECT_STATUS = 0x042,
	ORD_XAM_TITLE_ID = 0x1CF,
	ORD_RTL_IMAGE_XEX_HEADER_FIELD = 0x12B,
	XEX_HEADER_IMPORT_LIBRARIES = 0x000103FF,
	LDR_XEX_HEADER_BASE = 0x58,
	MAX_PACKET = 1400,
	QUEUE_LEN = 128,
	MAX_SOCKETS = 32,
};

/* sockaddr_in as the console lays it out: family (big-endian), port, address. */
typedef struct {
	uint16_t family;
	uint16_t port;
	uint32_t addr;
	uint8_t zero[8];
} SOCKADDR_IN;

/* ------------------------------------------------------------ xam's calls */

typedef int32_t (*fn_bind)(uint32_t, int32_t, const SOCKADDR_IN *, int32_t);
typedef int32_t (*fn_sendto)(uint32_t, int32_t, const void *, int32_t, int32_t, const SOCKADDR_IN *, int32_t);
typedef int32_t (*fn_recvfrom)(uint32_t, int32_t, void *, int32_t, int32_t, SOCKADDR_IN *, int32_t *);
typedef int32_t (*fn_select)(uint32_t, int32_t, WSA_FD_SET *, WSA_FD_SET *, WSA_FD_SET *, const WSA_TIMEVAL *);
typedef int32_t (*fn_xn_to_in)(uint32_t, const XNADDR *, const uint8_t *, uint32_t *);
typedef int32_t (*fn_in_to_xn)(uint32_t, uint32_t, XNADDR *, uint8_t *);
typedef int32_t (*fn_in)(uint32_t, uint32_t);
typedef int32_t (*fn_wsastartupex)(uint32_t, uint16_t, void *, uint32_t);
typedef uint32_t (*fn_title_id)(void);
typedef void *(*fn_header_field)(const void *, uint32_t);

static fn_bind real_bind;
static fn_sendto real_sendto;
static fn_recvfrom real_recvfrom;
static fn_select real_select;
static fn_xn_to_in real_xn_to_in;
static fn_in_to_xn real_in_to_xn;
static fn_in real_xnet_connect, real_connect_status, real_unregister;
static fn_wsastartupex wsa_startup_ex;
static fn_title_id title_id;
static fn_header_field header_field;

static void *resolve(const char *module, uint32_t ordinal)
{
	HANDLE handle = 0;
	void *address = NULL;
	if (XexGetModuleHandle(module, &handle) != 0 || !handle)
		return NULL;
	if (XexGetProcedureAddress(handle, ordinal, &address) != 0)
		return NULL;
	return address;
}

/* ------------------------------------------------------------ small things */

static uint32_t now_ms(void)
{
	uint64_t t;
	KeQuerySystemTime(&t); /* 100 ns since 1601 */
	return (uint32_t)(t / 10000u);
}

static void sleep_ms(uint32_t ms)
{
	const int64_t interval = -(int64_t)ms * 10000;
	KeDelayExecutionThread(0, 0, &interval);
}

static void flush_code(void *address, uint32_t bytes)
{
	uintptr_t p = (uintptr_t)address & ~(uintptr_t)127;
	const uintptr_t end = (uintptr_t)address + bytes;
	for (; p < end; p += 128)
		__asm__ volatile("dcbst 0,%0\n\tsync\n\ticbi 0,%0" : : "r"(p) : "memory");
	__asm__ volatile("sync\n\tisync" : : : "memory");
}

static void ip_text(uint32_t ip, char *out)
{
	int pos = 0;
	for (int i = 0; i < 4; i++) {
		const unsigned v = (ip >> (24 - 8 * i)) & 0xFF;
		if (v >= 100)
			out[pos++] = (char)('0' + v / 100);
		if (v >= 10)
			out[pos++] = (char)('0' + (v / 10) % 10);
		out[pos++] = (char)('0' + v % 10);
		if (i < 3)
			out[pos++] = '.';
	}
	out[pos] = 0;
}

/* Reads a short text file in the plugin's folder, trimmed; 0 if it isn't there. */
static int read_config(const char *name, char *out, uint32_t cap)
{
	char path[96];
	const char *dir = DIR_PATH;
	uint32_t n = 0;
	while (*dir && n < sizeof path - 1)
		path[n++] = *dir++;
	while (*name && n < sizeof path - 1)
		path[n++] = *name++;
	path[n] = 0;
	const ANSI_STRING string = { .length = (uint16_t)n, .maximum_length = (uint16_t)(n + 1), .pointer = path };
	const OBJECT_ATTRIBUTES attributes = { .name = &string };
	IO_STATUS_BLOCK io;
	HANDLE file;
	if (!NT_SUCCESS(NtCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL,
			FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
		return 0;
	const uint64_t offset = 0;
	uint32_t got = 0;
	if (NT_SUCCESS(NtReadFile(file, 0, NULL, NULL, &io, out, cap - 1, &offset)))
		got = io.information;
	NtClose(file);
	while (got && (out[got - 1] == '\r' || out[got - 1] == '\n' || out[got - 1] == ' ' || out[got - 1] == '\t'))
		got--;
	out[got] = 0;
	return got > 0;
}

/* "A.B.C.D:PORT" */
static int parse_relay_ip(const char *text, SOCKADDR_IN *out)
{
	uint32_t field[5] = { 0 };
	int n = 0, digits = 0;
	for (const char *p = text;; p++) {
		if (*p >= '0' && *p <= '9') {
			field[n] = field[n] * 10 + (uint32_t)(*p - '0');
			if (++digits > 5)
				return 0;
			continue;
		}
		if (!digits)
			return 0;
		if (*p == 0)
			break;
		if (n >= 4 || (n < 3 && *p != '.') || (n == 3 && *p != ':'))
			return 0;
		n++;
		digits = 0;
	}
	if (n != 4 || field[0] > 255 || field[1] > 255 || field[2] > 255 || field[3] > 255 || !field[4] ||
		field[4] > 0xFFFF)
		return 0;
	memset(out, 0, sizeof *out);
	out->family = X_AF_INET;
	out->port = (uint16_t)field[4];
	out->addr = field[0] << 24 | field[1] << 16 | field[2] << 8 | field[3];
	return 1;
}

/* "A.B.C.D:PORT", or "NAME:PORT" (relay.example.com:31000): a name goes in relay_name, to look up */
static char relay_name[64];

static int parse_relay(const char *text, SOCKADDR_IN *out)
{
	if (parse_relay_ip(text, out))
		return 1;
	const char *colon = NULL;
	uint32_t n = 0;
	for (const char *p = text; *p; p++, n++) {
		const char c = *p;
		if (colon) { /* (the port: digits only) */
			if (c < '0' || c > '9')
				return 0;
		} else if (c == ':') {
			colon = p;
		} else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
				   c == '.')) {
			return 0;
		}
	}
	if (!colon || colon == text || (uint32_t)(colon - text) >= sizeof relay_name)
		return 0;
	uint32_t port = 0;
	for (const char *p = colon + 1; *p; p++)
		port = port * 10 + (uint32_t)(*p - '0');
	if (!colon[1] || !port || port > 0xFFFF || n - (uint32_t)(colon - text) > 6)
		return 0;
	memcpy(relay_name, text, (size_t)(colon - text));
	relay_name[colon - text] = 0;
	memset(out, 0, sizeof *out);
	out->family = X_AF_INET;
	out->port = (uint16_t)port;
	out->addr = 0; /* (until the lookup answers) */
	return 1;
}

/* ------------------------------------------------------------ state */

static RTL_CRITICAL_SECTION lock;
static xbx_host host;
/* Every PC packet is checked before the game sees it (crossplay/console/xbx_filter.h). */
static xbx_filter filter;
static volatile int active;
static int32_t relay_socket = -1;
static SOCKADDR_IN relay;

/* What each PC told the game about itself, as the game hands it back. */
static struct {
	uint32_t token;
	XNADDR xnaddr;
	uint8_t kid[8];
	int have_kid;
} peers[MAX_PEERS];

/* Packets from PCs, waiting for the game's recvfrom. */
static struct {
	uint32_t vaddr;
	uint16_t from_port, to_port;
	int32_t length;
	uint8_t data[MAX_PACKET];
} queue[QUEUE_LEN];
static int queue_head, queue_count;

/* The game's sockets and the ports they're bound to. */
static struct {
	int32_t socket;
	uint16_t port;
} ports[MAX_SOCKETS];

static uint32_t stat_hooked_sends, stat_hooked_recvs;

/* Tracing, to see how the game reads its sockets: the first calls of each kind, per socket. */
#define TRACE_SOCKETS 16
static struct {
	int32_t socket;
	uint16_t recvfrom, select, other;
} trace[TRACE_SOCKETS];
static uint16_t *trace_count(int32_t s, int kind)
{
	static uint16_t spare;
	for (int i = 0; i < TRACE_SOCKETS; i++) {
		if (!trace[i].socket)
			trace[i].socket = s;
		if (trace[i].socket == s)
			return kind == 0 ? &trace[i].recvfrom : kind == 1 ? &trace[i].select : &trace[i].other;
	}
	return &spare;
}
/* 1 for a call worth logging: the first 6, then every 2000th */
static int trace_this(int32_t s, int kind)
{
	uint16_t *n = trace_count(s, kind);
	const uint16_t c = ++*n;
	if (c == 0xFFFF)
		*n = 6;
	return c <= 6 || c % 2000 == 0;
}

static int is_vaddr(uint32_t ip)
{
	return ip - VADDR_BASE < MAX_PEERS;
}

static void track_port(int32_t s, uint16_t port)
{
	int free = -1;
	for (int i = 0; i < MAX_SOCKETS; i++) {
		if (ports[i].port && ports[i].socket == s) {
			ports[i].port = port;
			return;
		}
		if (!ports[i].port && free < 0)
			free = i;
	}
	if (free >= 0) {
		ports[free].socket = s;
		ports[free].port = port;
	}
}

static uint16_t port_of(uint32_t caller, int32_t s)
{
	for (int i = 0; i < MAX_SOCKETS; i++)
		if (ports[i].port && ports[i].socket == s)
			return ports[i].port;
	/* bound before the hooks went in, or implicitly by a first send */
	SOCKADDR_IN a;
	int32_t length = sizeof a;
	typedef int32_t (*fn_getsockname)(uint32_t, int32_t, SOCKADDR_IN *, int32_t *);
	static fn_getsockname get;
	if (!get)
		get = (fn_getsockname)resolve("xam.xex", 0x009);
	if (get && get(caller, s, &a, &length) == 0 && a.port) {
		track_port(s, a.port);
		return a.port;
	}
	return 0;
}

static void queue_push(uint32_t vaddr, uint16_t from_port, uint16_t to_port, const void *data, int length)
{
	if (length < 0 || length > MAX_PACKET)
		return;
	/* No PC takes more than a third of the queue: one can't crowd the others' packets out. */
	int mine = 0;
	for (int i = 0; i < queue_count; i++)
		mine += queue[(queue_head + i) % QUEUE_LEN].vaddr == vaddr;
	if (mine >= QUEUE_LEN / 3)
		return;
	if (queue_count == QUEUE_LEN) { /* full: the oldest goes */
		queue_head = (queue_head + 1) % QUEUE_LEN;
		queue_count--;
	}
	const int slot = (queue_head + queue_count) % QUEUE_LEN;
	queue[slot].vaddr = vaddr;
	queue[slot].from_port = from_port;
	queue[slot].to_port = to_port;
	queue[slot].length = length;
	memcpy(queue[slot].data, data, (size_t)length);
	queue_count++;
}

/* The oldest packet for port, taken out of the queue; under the lock. */
static int queue_pop(uint16_t port, int take, void *out, int32_t cap, uint32_t *vaddr, uint16_t *from_port)
{
	for (int i = 0; i < queue_count; i++) {
		const int at = (queue_head + i) % QUEUE_LEN;
		if (queue[at].to_port != port)
			continue;
		if (!take)
			return 1;
		const int32_t n = queue[at].length < cap ? queue[at].length : cap;
		memcpy(out, queue[at].data, (size_t)n);
		*vaddr = queue[at].vaddr;
		*from_port = queue[at].from_port;
		for (int j = i; j > 0; j--)
			queue[(queue_head + j) % QUEUE_LEN] = queue[(queue_head + j - 1) % QUEUE_LEN];
		queue_head = (queue_head + 1) % QUEUE_LEN;
		queue_count--;
		return n ? n : -2; /* (an empty datagram) */
	}
	return 0;
}

static int peer_index(uint32_t vaddr)
{
	return is_vaddr(vaddr) ? (int)(vaddr - VADDR_BASE) : -1;
}

/* ------------------------------------------------------------ the core's platform */

static int plat_send_relay(void *ctx, const void *data, int length)
{
	(void)ctx;
	if (relay_socket < 0 || !relay.addr)
		return -1;
	return real_sendto(XNCALLER_SYSAPP, relay_socket, data, length, 0, &relay, sizeof relay);
}

static int plat_inject(void *ctx, uint32_t vaddr, uint16_t from_port, uint16_t to_port, const void *data, int length)
{
	(void)ctx;
	/* A VegasLink PC puts the port it's for first (the header has only its own; port/runtime/net.cpp). */
	if (length < 2)
		return 0;
	const uint8_t *bytes = data;
	to_port = (uint16_t)(bytes[0] << 8 | bytes[1]);
	data = bytes + 2;
	length -= 2;
	int blocked_now = 0;
	const int verdict = xbx_filter_check(&filter, peer_index(vaddr), now_ms(), to_port, data, length, &blocked_now);
	if (verdict != XBXF_PASS) {
		static int told;
		char ip[16];
		ip_text(vaddr, ip);
		if (blocked_now) {
			const xbxf_peer *p = &filter.peers[peer_index(vaddr)];
			const int flood = p->dropped[XBXF_FLOOD] > p->dropped[XBXF_SHAPE] + p->dropped[XBXF_SIZE];
			xsdk_plugin_log("vegaslink: PC %s blocked for 5 minutes (%s) - nothing from it reaches the game", ip,
				flood ? "flooding" : "malformed packets");
		} else if (told < 30 && verdict != XBXF_BLOCKED) {
			told++;
			xsdk_plugin_log("vegaslink: dropped a %s packet from PC %s for port %u (%d bytes)", xbx_filter_reason(verdict),
				ip, (unsigned)to_port, length);
		}
		return 0;
	}
	static int logged;
	if (logged < 20) {
		logged++;
		xsdk_plugin_log("vegaslink: PC packet from port %u for port %u, %d bytes", (unsigned)from_port, (unsigned)to_port, length);
	}
	queue_push(vaddr, from_port, to_port, data, length);
	return 0;
}

static uint32_t plat_now(void *ctx)
{
	(void)ctx;
	return now_ms();
}

static uint32_t plat_unix_time(void *ctx)
{
	(void)ctx;
	uint64_t t;
	KeQuerySystemTime(&t);
	return (uint32_t)((t - 116444736000000000ull) / 10000000u);
}

static void plat_peer_event(void *ctx, uint32_t token, uint32_t vaddr, int opened)
{
	(void)ctx;
	char ip[16];
	ip_text(vaddr, ip);
	if (opened)
		xbx_filter_reset_peer(&filter, peer_index(vaddr), now_ms());   /* (a new PC in the slot: a clean start) */
	xsdk_plugin_log("vegaslink: PC %08X %s as %s", (unsigned)token, opened ? "joined" : "left", ip);
}

static void plat_log(void *ctx, const char *message)
{
	(void)ctx;
	xsdk_plugin_log("vegaslink: %s", message);
}

/* ------------------------------------------------------------ the hooks */

static int32_t hook_bind(uint32_t caller, int32_t s, const SOCKADDR_IN *name, int32_t length)
{
	const int32_t r = real_bind(caller, s, name, length);
	if (r == 0 && name && length >= 8 && name->family == X_AF_INET && name->port) {
		RtlEnterCriticalSection(&lock);
		track_port(s, name->port);
		RtlLeaveCriticalSection(&lock);
		xsdk_plugin_log("vegaslink: game socket %d bound to port %u", (int)s, (unsigned)name->port);
	}
	return r;
}

/* To a PC: the port it's from first (the header carries only the PC's; port/runtime/net.cpp). Under the lock. */
static void send_to_pc(uint32_t vaddr, uint16_t to_port, uint16_t from_port, const void *buffer, int32_t length)
{
	static uint8_t packet[2 + MAX_PACKET];
	if (length < 0 || length > MAX_PACKET)
		return;
	packet[0] = (uint8_t)(from_port >> 8);
	packet[1] = (uint8_t)from_port;
	memcpy(packet + 2, buffer, (size_t)length);
	xbx_host_on_game_send(&host, vaddr, to_port, from_port, packet, length + 2);
	static int logged;
	if (logged < 20) {
		logged++;
		xsdk_plugin_log("vegaslink: game packet from port %u to a PC's port %u, %d bytes", (unsigned)from_port,
			(unsigned)to_port, (int)length);
	}
}

static int32_t hook_sendto(uint32_t caller, int32_t s, const void *buffer, int32_t length, int32_t flags,
	const SOCKADDR_IN *to, int32_t to_length)
{
	if (!active || !to || to_length < 8 || to->family != X_AF_INET)
		return real_sendto(caller, s, buffer, length, flags, to, to_length);
	RtlEnterCriticalSection(&lock);
	const uint16_t port = port_of(caller, s);
	RtlLeaveCriticalSection(&lock);
	if (is_vaddr(to->addr)) {
		RtlEnterCriticalSection(&lock);
		send_to_pc(to->addr, to->port, port, buffer, length);
		stat_hooked_sends++;
		RtlLeaveCriticalSection(&lock);
		return length;
	}
	/* A broadcast (System Link's discovery) reaches the PCs too. */
	if (to->addr == 0xFFFFFFFFu || (to->addr & 0xFF) == 0xFF) {
		RtlEnterCriticalSection(&lock);
		for (int i = 0; i < MAX_PEERS; i++)
			if (host.peers[i].used)
				send_to_pc(host.peers[i].vaddr, to->port, port, buffer, length);
		RtlLeaveCriticalSection(&lock);
	}
	return real_sendto(caller, s, buffer, length, flags, to, to_length);
}

static int32_t hook_recvfrom(uint32_t caller, int32_t s, void *buffer, int32_t length, int32_t flags,
	SOCKADDR_IN *from, int32_t *from_length)
{
	if (active) {
		uint32_t vaddr = 0;
		uint16_t from_port = 0;
		RtlEnterCriticalSection(&lock);
		const uint16_t port = port_of(caller, s);
		const int n = port ? queue_pop(port, 1, buffer, length, &vaddr, &from_port) : 0;
		if (n)
			stat_hooked_recvs++;
		RtlLeaveCriticalSection(&lock);
		if (n) {
			if (from && from_length && *from_length >= 16) {
				memset(from, 0, sizeof *from);
				from->family = X_AF_INET;
				from->port = from_port;
				from->addr = vaddr;
				*from_length = 16;
			}
			return n < 0 ? 0 : n;
		}
	}
	const int32_t r = real_recvfrom(caller, s, buffer, length, flags, from, from_length);
	if (trace_this(s, 0))
		xsdk_plugin_log("vegaslink: trace recvfrom socket %d port %u caller %u flags %d -> %d", (int)s,
			(unsigned)port_of(caller, s), (unsigned)caller, (int)flags, (int)r);
	return r;
}

/* A socket with a PC's packet waiting reads as readable. */
static int32_t hook_select(uint32_t caller, int32_t count, WSA_FD_SET *read, WSA_FD_SET *write, WSA_FD_SET *except,
	const WSA_TIMEVAL *timeout)
{
	if (active && read && read->count) {
		WSA_FD_SET ready;
		ready.count = 0;
		RtlEnterCriticalSection(&lock);
		for (uint32_t i = 0; i < read->count && i < WSA_FD_SET_SOCKETS; i++) {
			const uint16_t port = port_of(caller, read->sockets[i]);
			if (port && queue_pop(port, 0, NULL, 0, NULL, NULL))
				ready.sockets[ready.count++] = read->sockets[i];
		}
		RtlLeaveCriticalSection(&lock);
		if (ready.count) {
			*read = ready;
			if (write)
				write->count = 0;
			if (except)
				except->count = 0;
			return (int32_t)ready.count;
		}
	}
	const int32_t first = read && read->count ? read->sockets[0] : write && write->count ? write->sockets[0] : -1;
	const int log = trace_this(first, 1);
	const uint32_t reads = read ? read->count : 0, writes = write ? write->count : 0;
	const int32_t r = real_select(caller, count, read, write, except, timeout);
	if (log)
		xsdk_plugin_log("vegaslink: trace select socket %d (%u read, %u write) timeout %d.%06d -> %d", (int)first,
			(unsigned)reads, (unsigned)writes, timeout ? (int)timeout->seconds : -1,
			timeout ? (int)timeout->microseconds : 0, (int)r);
	return r;
}


/* ------------------------------------------------------------ Xbox Live sessions (XGI) */

/* The game's session calls go to XAM's XGI app (0xFB) as messages: XMsgStartIORequest(app, message, overlapped,
   buffer, length) and its Ex form. Watched here so that:
     - the session the console hosts (XSessionCreate, 0x000B0010) is reported to the relay: PCs join it from
       the Xbox Live menu (its XNKID, host XNADDR and XNKEY);
     - PC players never reach Microsoft's service: joins, leaves and stats writes (0x000B0012/13/25) that name
       only PC players (offline XUIDs, 0xE0... - port/runtime/xam.cpp) complete here; ones that mix them with
       the console's own players go on without the PCs. */
enum {
	XGI_APP = 0xFB,
	XGI_SESSION_CREATE = 0x000B0010,
	XGI_SESSION_DELETE = 0x000B0011,
	XGI_SESSION_JOIN = 0x000B0012,
	XGI_SESSION_LEAVE = 0x000B0013,
	XGI_STATS_WRITE = 0x000B0025,
	XGI_SET_CONTEXT = 0x000B0006,
	XGI_SET_PROPERTY = 0x000B0007,
	XSESSION_CREATE_HOST = 0x1,
	ORD_XMSG_IN_PROCESS = 0x1F4,
	ERROR_IO_PENDING_X = 997,
	ORD_XMSG_START_IO = 0x1F7,
	ORD_XMSG_START_IO_EX = 0x1FC,
};

typedef uint32_t (*fn_xmsg)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	uint32_t, uint32_t);
static fn_xmsg real_xmsg_start_io, real_xmsg_start_io_ex;

static uint32_t rd32(uint32_t a);

/* The host's contexts and properties (XUserSetContext / XUserSetPropertyEx: game type, map, ...): Live gives
 * them back with a search result, so the PCs' search shows the game as it is. Reported as one blob
 * (party_attr): public slots, private slots (u32 each), context count (u8), contexts (id, value: u32 each),
 * property count (u8), properties (id u32, size u16, value). */
enum { ATTR_CTX_MAX = 16, ATTR_PROP_MAX = 24, ATTR_VALUE_MAX = 64 };
static struct {
	uint32_t ctx_id[ATTR_CTX_MAX], ctx_value[ATTR_CTX_MAX];
	uint32_t prop_id[ATTR_PROP_MAX];
	uint16_t prop_size[ATTR_PROP_MAX];
	uint8_t prop_value[ATTR_PROP_MAX][ATTR_VALUE_MAX];
	uint32_t contexts, properties, public_slots, private_slots;
} attr;
static volatile uint32_t attr_serial;
static uint32_t attr_reported;

static void attr_context(uint32_t id, uint32_t value)
{
	RtlEnterCriticalSection(&lock);
	uint32_t k = 0;
	while (k < attr.contexts && attr.ctx_id[k] != id)
		k++;
	if (k < ATTR_CTX_MAX && (k == attr.contexts || attr.ctx_value[k] != value)) {
		attr.ctx_id[k] = id;
		attr.ctx_value[k] = value;
		if (k == attr.contexts)
			attr.contexts++;
		attr_serial++;
	}
	RtlLeaveCriticalSection(&lock);
}

static void attr_property(uint32_t id, uint32_t size, uint32_t data)
{
	if (!data || !size || !MmIsAddressValid((void *)(uintptr_t)data))
		return;
	if (size > ATTR_VALUE_MAX)
		size = ATTR_VALUE_MAX;
	RtlEnterCriticalSection(&lock);
	uint32_t k = 0;
	while (k < attr.properties && attr.prop_id[k] != id)
		k++;
	if (k < ATTR_PROP_MAX && (k == attr.properties || attr.prop_size[k] != size ||
			memcmp(attr.prop_value[k], (const void *)(uintptr_t)data, size))) {
		attr.prop_id[k] = id;
		attr.prop_size[k] = (uint16_t)size;
		memcpy(attr.prop_value[k], (const void *)(uintptr_t)data, size);
		if (k == attr.properties)
			attr.properties++;
		attr_serial++;
	}
	RtlLeaveCriticalSection(&lock);
}

/* {user, unused, xuid (8), id, value} / {user, unused, xuid (8), id, size, data} */
static void watch_attr(uint32_t message, uint32_t buffer)
{
	if (message == XGI_SET_CONTEXT)
		attr_context(rd32(buffer + 16), rd32(buffer + 20));
	else if (message == XGI_SET_PROPERTY)
		attr_property(rd32(buffer + 16), rd32(buffer + 20), rd32(buffer + 24));
}

/* the hosted session's XSESSION_INFO (XNKID 8, XNADDR 36, XNKEY 16), read once XAM has filled it in */
static volatile uint32_t party_info_ptr;
static uint8_t party_reported[60];

static int is_pc_xuid(uint64_t xuid)
{
	return (xuid >> 56) == 0xE0;
}

static uint32_t rd32(uint32_t a)
{
	return *(volatile uint32_t *)(uintptr_t)a;
}

static uint64_t rd64(uint32_t a)
{
	return (uint64_t)rd32(a) << 32 | rd32(a + 4);
}

/* finishes a message here, as XAM would: success, the event set */
static uint32_t complete_here(uint32_t overlapped)
{
	if (!overlapped)
		return 0;
	XAM_OVERLAPPED *o = (XAM_OVERLAPPED *)(uintptr_t)overlapped;
	o->length = 0;
	o->extended_error = 0;
	o->result = 0;
	if (o->event)
		NtSetEvent(o->event, NULL);
	return ERROR_IO_PENDING_X;
}

/* XGI_SESSION_MANAGE {obj, count, xuids, indices, private_slots}: copies without the PC players, kept until reused */
#define MANAGE_COPIES 8
static struct {
	uint32_t manage[5];
	uint64_t xuids[32];
	uint32_t privates[32];
} manage_copy[MANAGE_COPIES];
static uint32_t manage_next;

static uint32_t xgi_message(fn_xmsg real, uint32_t app, uint32_t message, uint32_t overlapped, uint32_t buffer,
	uint32_t length, uint32_t f, uint32_t g, uint32_t h, uint32_t i, uint32_t j)
{
	if (app == XGI_APP && buffer && MmIsAddressValid((void *)(uintptr_t)buffer)) {
		switch (message) {
		case XGI_SESSION_CREATE:
			/* {obj, flags, public, private, user, session_info, nonce} */
			if (rd32(buffer + 4) & XSESSION_CREATE_HOST) {
				party_info_ptr = rd32(buffer + 20);
				RtlEnterCriticalSection(&lock);
				attr.public_slots = rd32(buffer + 8);
				attr.private_slots = rd32(buffer + 12);
				attr_serial++;
				RtlLeaveCriticalSection(&lock);
				xsdk_plugin_log("vegaslink: the game hosts a session (flags %08x, %u public slots)",
					(unsigned)rd32(buffer + 4), (unsigned)rd32(buffer + 8));
			}
			break;
		case XGI_SESSION_DELETE:
			if (party_info_ptr) {
				party_info_ptr = 0;
				xsdk_plugin_log("vegaslink: the hosted session ended");
			}
			break;
		case XGI_SESSION_JOIN:
		case XGI_SESSION_LEAVE: {
			const uint32_t count = rd32(buffer + 4), xuids = rd32(buffer + 8), privates = rd32(buffer + 16);
			if (!xuids || !count || count > 32)
				break; /* (local players: by index) */
			uint32_t pcs = 0;
			for (uint32_t k = 0; k < count; k++)
				pcs += is_pc_xuid(rd64(xuids + 8 * k));
			if (!pcs)
				break;
			xsdk_plugin_log("vegaslink: session %s of %u player(s), %u of them PC: %s", message == XGI_SESSION_JOIN ?
				"join" : "leave", (unsigned)count, (unsigned)pcs, pcs == count ? "kept here" : "the rest go on");
			if (pcs == count)
				return complete_here(overlapped);
			RtlEnterCriticalSection(&lock);
			const uint32_t c = manage_next++ % MANAGE_COPIES;
			uint32_t n = 0;
			for (uint32_t k = 0; k < count; k++) {
				const uint64_t x = rd64(xuids + 8 * k);
				if (is_pc_xuid(x))
					continue;
				manage_copy[c].xuids[n] = x;
				manage_copy[c].privates[n] = privates ? rd32(privates + 4 * k) : 0;
				n++;
			}
			manage_copy[c].manage[0] = rd32(buffer);
			manage_copy[c].manage[1] = n;
			manage_copy[c].manage[2] = (uint32_t)(uintptr_t)manage_copy[c].xuids;
			manage_copy[c].manage[3] = rd32(buffer + 12);
			manage_copy[c].manage[4] = privates ? (uint32_t)(uintptr_t)manage_copy[c].privates : 0;
			RtlLeaveCriticalSection(&lock);
			return real(app, message, overlapped, (uint32_t)(uintptr_t)manage_copy[c].manage, length, f, g, h, i, j);
		}
		case XGI_SET_CONTEXT:
		case XGI_SET_PROPERTY:
			watch_attr(message, buffer);
			break;
		case XGI_STATS_WRITE:
			/* {obj, pad, xuid (8), views, views_ptr} */
			if (is_pc_xuid(rd64(buffer + 8)))
				return complete_here(overlapped);
			break;
		default:
			break;
		}
	}
	return real(app, message, overlapped, buffer, length, f, g, h, i, j);
}

static uint32_t hook_xmsg_start_io(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g,
	uint32_t h, uint32_t i, uint32_t j)
{
	return xgi_message(real_xmsg_start_io, a, b, c, d, e, f, g, h, i, j);
}

typedef uint32_t (*fn_xmsg_in_process)(uint32_t, uint32_t, uint32_t, uint32_t);
static fn_xmsg_in_process real_xmsg_in_process;

static uint32_t hook_xmsg_in_process(uint32_t app, uint32_t message, uint32_t buffer, uint32_t length)
{
	if (app == XGI_APP && buffer && MmIsAddressValid((void *)(uintptr_t)buffer))
		watch_attr(message, buffer);
	return real_xmsg_in_process(app, message, buffer, length);
}

static uint32_t hook_xmsg_start_io_ex(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f,
	uint32_t g, uint32_t h, uint32_t i, uint32_t j)
{
	return xgi_message(real_xmsg_start_io_ex, a, b, c, d, e, f, g, h, i, j);
}

/* XNetQosListen(caller, *XNKID, *data, size, bits_per_sec, flags): the data the session answers QoS
 * probes with (its name, map, players...) - the PCs' lookups go to the relay, so it goes there too */
enum { ORD_XNET_QOS_LISTEN = 0x045, QOS_LISTEN_SET_DATA = 0x04, QOS_MAX = 256 };
typedef int32_t (*fn_qos_listen)(uint32_t, const void *, const void *, uint32_t, uint32_t, uint32_t);
static fn_qos_listen real_qos_listen;
static uint8_t qos_data[QOS_MAX];
static volatile uint32_t qos_len, qos_serial;
static uint32_t qos_reported;

static int32_t hook_qos_listen(uint32_t caller, const void *kid, const void *data, uint32_t size, uint32_t bps,
	uint32_t flags)
{
	if ((flags & QOS_LISTEN_SET_DATA) && data && size && MmIsAddressValid((void *)data)) {
		const uint32_t n = size < QOS_MAX ? size : QOS_MAX;
		RtlEnterCriticalSection(&lock);
		memcpy(qos_data, data, n);
		qos_len = n;
		qos_serial++;
		RtlLeaveCriticalSection(&lock);
	}
	return real_qos_listen(caller, kid, data, size, bps, flags);
}

/* the plugin thread: the hosted session's details, once XAM has written them, go into the hellos */
static void update_party(void)
{
	const uint32_t p = party_info_ptr;
	uint8_t info[60];
	if (p && MmIsAddressValid((void *)(uintptr_t)p) && MmIsAddressValid((void *)(uintptr_t)(p + 59)))
		memcpy(info, (const void *)(uintptr_t)p, 60);
	else
		memset(info, 0, sizeof info);
	int set = 0;
	for (int k = 0; k < 8; k++)
		set |= info[k];
	if (!set)
		memset(info, 0, sizeof info);
	if (attr_serial != attr_reported) {
		uint8_t blob[8 + 1 + 8 * ATTR_CTX_MAX + 1 + ATTR_PROP_MAX * (6 + ATTR_VALUE_MAX)];
		uint32_t n = 0;
		RtlEnterCriticalSection(&lock);
		attr_reported = attr_serial;
		const uint32_t words[2] = { attr.public_slots, attr.private_slots };
		for (int w = 0; w < 2; w++)
			for (int b = 24; b >= 0; b -= 8)
				blob[n++] = (uint8_t)(words[w] >> b);
		blob[n++] = (uint8_t)attr.contexts;
		for (uint32_t k = 0; k < attr.contexts; k++) {
			for (int b = 24; b >= 0; b -= 8)
				blob[n++] = (uint8_t)(attr.ctx_id[k] >> b);
			for (int b = 24; b >= 0; b -= 8)
				blob[n++] = (uint8_t)(attr.ctx_value[k] >> b);
		}
		/* (as many properties as the hello has room for: XBX_ATTR_MAX bytes in all) */
		const uint32_t count_at = n++;
		uint32_t props = 0;
		for (uint32_t k = 0; k < attr.properties; k++) {
			if (n + 6 + attr.prop_size[k] > XBX_ATTR_MAX)
				break;
			for (int b = 24; b >= 0; b -= 8)
				blob[n++] = (uint8_t)(attr.prop_id[k] >> b);
			blob[n++] = (uint8_t)(attr.prop_size[k] >> 8);
			blob[n++] = (uint8_t)attr.prop_size[k];
			memcpy(blob + n, attr.prop_value[k], attr.prop_size[k]);
			n += attr.prop_size[k];
			props++;
		}
		blob[count_at] = (uint8_t)props;
		xbx_host_set_party_attr(&host, blob, (int)n);
		const uint32_t contexts = attr.contexts;
		RtlLeaveCriticalSection(&lock);
		xsdk_plugin_log("vegaslink: the session's slots, %u context(s) and %u propert%s go to the relay",
			(unsigned)contexts, (unsigned)props, props == 1 ? "y" : "ies");
	}
	if (qos_serial != qos_reported) {
		RtlEnterCriticalSection(&lock);
		qos_reported = qos_serial;
		xbx_host_set_party_qos(&host, qos_data, (int)qos_len);
		RtlLeaveCriticalSection(&lock);
		xsdk_plugin_log("vegaslink: the session's QoS data (%u bytes) goes to the relay", (unsigned)qos_len);
	}
	if (!memcmp(info, party_reported, 60))
		return;
	memcpy(party_reported, info, 60);
	RtlEnterCriticalSection(&lock);
	xbx_host_set_party(&host, set ? info : NULL, info + 8, info + 44);
	RtlLeaveCriticalSection(&lock);
	if (set)
		xsdk_plugin_log("vegaslink: reporting the hosted session %02x%02x%02x%02x%02x%02x%02x%02x to the relay",
			info[0], info[1], info[2], info[3], info[4], info[5], info[6], info[7]);
	else
		xsdk_plugin_log("vegaslink: no hosted session to report");
}

static uint32_t marked_token(const XNADDR *x)
{
	if (x->ethernet[0] != MAC_MARK0 || x->ethernet[1] != MAC_MARK1)
		return 0;
	return (uint32_t)x->ethernet[2] << 24 | (uint32_t)x->ethernet[3] << 16 | (uint32_t)x->ethernet[4] << 8 |
		x->ethernet[5];
}

/* XNetXnAddrToInAddr(caller, *XNADDR, *XNKID, *IN_ADDR): a PC's becomes its virtual address. */
static int32_t hook_xn_to_in(uint32_t caller, const XNADDR *x, const uint8_t *kid, uint32_t *in)
{
	const uint32_t token = active && x ? marked_token(x) : 0;
	if (!token)
		return real_xn_to_in(caller, x, kid, in);
	RtlEnterCriticalSection(&lock);
	const uint32_t vaddr = xbx_host_peer_open(&host, token);
	const int i = peer_index(vaddr);
	if (i >= 0) {
		peers[i].token = token;
		peers[i].xnaddr = *x;
		if (kid) {
			memcpy(peers[i].kid, kid, 8);
			peers[i].have_kid = 1;
		}
	}
	RtlLeaveCriticalSection(&lock);
	if (!vaddr)
		return real_xn_to_in(caller, x, kid, in);
	char ip[16];
	ip_text(vaddr, ip);
	xsdk_plugin_log("vegaslink: XNADDR of PC %08X -> %s", (unsigned)token, ip);
	*in = vaddr;
	return 0;
}

/* XNetInAddrToXnAddr(caller, IN_ADDR, *XNADDR, *XNKID) */
static int32_t hook_in_to_xn(uint32_t caller, uint32_t in, XNADDR *x, uint8_t *kid)
{
	const int i = active ? peer_index(in) : -1;
	if (i < 0)
		return real_in_to_xn(caller, in, x, kid);
	RtlEnterCriticalSection(&lock);
	if (x) {
		if (peers[i].token) {
			*x = peers[i].xnaddr;
		} else { /* known only by its packets so far */
			const uint32_t token = host.peers[i].token;
			memset(x, 0, sizeof *x);
			x->address = in;
			x->ethernet[0] = MAC_MARK0;
			x->ethernet[1] = MAC_MARK1;
			x->ethernet[2] = (uint8_t)(token >> 24);
			x->ethernet[3] = (uint8_t)(token >> 16);
			x->ethernet[4] = (uint8_t)(token >> 8);
			x->ethernet[5] = (uint8_t)token;
		}
	}
	if (kid) {
		if (peers[i].have_kid)
			memcpy(kid, peers[i].kid, 8);
		else
			memset(kid, 0, 8);
	}
	RtlLeaveCriticalSection(&lock);
	return 0;
}

static int32_t hook_xnet_connect(uint32_t caller, uint32_t in)
{
	return active && is_vaddr(in) ? 0 : real_xnet_connect(caller, in);
}

static int32_t hook_connect_status(uint32_t caller, uint32_t in)
{
	return active && is_vaddr(in) ? XNET_CONNECT_STATUS_CONNECTED : real_connect_status(caller, in);
}

static int32_t hook_unregister(uint32_t caller, uint32_t in)
{
	return active && is_vaddr(in) ? 0 : real_unregister(caller, in);
}

/* ------------------------------------------------------------ patching the title */

/* xex2_import_library: size, digest[20], id, version, version_min, name_index (u16), count (u16), then count
   record addresses (xenia:src/xenia/kernel/util/xex2_info.h:736-744). For each function a title imports, two
   records: its variable (the import address table slot, which the loader fills with the export's address) and,
   right after it, its thunk (4 instructions the loader writes to branch there). */
typedef struct {
	uint32_t size;
	uint8_t digest[20];
	uint32_t id, version, version_min;
	uint16_t name_index, count;
	uint32_t records[];
} IMPORT_LIBRARY;

/* Points the title's import of `target` at hook: its table slot and its thunk. Returns how many it changed. */
static int patch_import(const void *xex_header, void *target, void *hook)
{
	const uint32_t *descriptor = header_field(xex_header, XEX_HEADER_IMPORT_LIBRARIES);
	if (!descriptor)
		return 0;
	/* size, string table size, string count, the strings, then the libraries */
	const uint32_t total = descriptor[0], strings = descriptor[1];
	const uint8_t *p = (const uint8_t *)(descriptor + 3) + strings;
	const uint8_t *const end = (const uint8_t *)descriptor + total;
	int changed = 0;
	while (p + sizeof(IMPORT_LIBRARY) <= end) {
		const IMPORT_LIBRARY *library = (const IMPORT_LIBRARY *)p;
		if (library->size < sizeof(IMPORT_LIBRARY))
			break;
		for (uint32_t i = 0; i + 1 < library->count; i++) {
			uint32_t *slot = (uint32_t *)(uintptr_t)library->records[i];
			if (!MmIsAddressValid(slot) || *slot != (uint32_t)(uintptr_t)target)
				continue;
			uint32_t *thunk = (uint32_t *)(uintptr_t)library->records[i + 1];
			if (!MmIsAddressValid(thunk))
				continue;
			const uint32_t to = (uint32_t)(uintptr_t)hook;
			*slot = to;
			/* lis r11,hi; ori r11,r11,lo; mtctr r11; bctr */
			thunk[0] = 0x3D600000u | (to >> 16);
			thunk[1] = 0x616B0000u | (to & 0xFFFF);
			thunk[2] = 0x7D6903A6u;
			thunk[3] = 0x4E800420u;
			flush_code(thunk, 16);
			flush_code(slot, 4);
			changed++;
		}
		p += library->size;
	}
	return changed;
}

typedef struct {
	const char *name;
	uint32_t ordinal;
	void **original;
	void *hook;
	int required;
} HOOK;

static HOOK hooks[] = {
	{ "bind", ORD_BIND, (void **)&real_bind, (void *)hook_bind, 0 },
	{ "sendto", ORD_SENDTO, (void **)&real_sendto, (void *)hook_sendto, 1 },
	{ "recvfrom", ORD_RECVFROM, (void **)&real_recvfrom, (void *)hook_recvfrom, 1 },
	{ "select", ORD_SELECT, (void **)&real_select, (void *)hook_select, 0 },
	{ "XNetXnAddrToInAddr", ORD_XNADDR_TO_INADDR, (void **)&real_xn_to_in, (void *)hook_xn_to_in, 1 },
	{ "XNetInAddrToXnAddr", ORD_INADDR_TO_XNADDR, (void **)&real_in_to_xn, (void *)hook_in_to_xn, 0 },
	{ "XNetConnect", ORD_XNET_CONNECT, (void **)&real_xnet_connect, (void *)hook_xnet_connect, 0 },
	{ "XNetGetConnectStatus", ORD_CONNECT_STATUS, (void **)&real_connect_status, (void *)hook_connect_status, 0 },
	{ "XNetUnregisterInAddr", ORD_UNREGISTER_INADDR, (void **)&real_unregister, (void *)hook_unregister, 0 },
	{ "XNetQosListen", ORD_XNET_QOS_LISTEN, (void **)&real_qos_listen, (void *)hook_qos_listen, 0 },
	{ "XMsgInProcessCall", ORD_XMSG_IN_PROCESS, (void **)&real_xmsg_in_process, (void *)hook_xmsg_in_process, 0 },
	{ "XMsgStartIORequest", ORD_XMSG_START_IO, (void **)&real_xmsg_start_io, (void *)hook_xmsg_start_io, 0 },
	{ "XMsgStartIORequestEx", ORD_XMSG_START_IO_EX, (void **)&real_xmsg_start_io_ex, (void *)hook_xmsg_start_io_ex, 0 },
};

static int resolve_all(void)
{
	for (size_t i = 0; i < sizeof hooks / sizeof hooks[0]; i++) {
		*hooks[i].original = resolve("xam.xex", hooks[i].ordinal);
		if (!*hooks[i].original) {
			xsdk_plugin_log("vegaslink: xam.xex has no export %#x (%s)", (unsigned)hooks[i].ordinal, hooks[i].name);
			return 0;
		}
	}
	wsa_startup_ex = (fn_wsastartupex)resolve("xam.xex", ORD_WSASTARTUPEX);
	title_id = (fn_title_id)resolve("xam.xex", ORD_XAM_TITLE_ID);
	header_field = (fn_header_field)resolve("xboxkrnl.exe", ORD_RTL_IMAGE_XEX_HEADER_FIELD);
	return title_id && header_field;
}

/* 1 once every required import is hooked, 0 to try again, -1 to give up on this title. */
static int install_hooks(HANDLE title)
{
	const void *xex_header = *(void *const *)((const uint8_t *)(uintptr_t)title + LDR_XEX_HEADER_BASE);
	if (!xex_header || !MmIsAddressValid(xex_header))
		return 0;
	int missing = 0;
	for (size_t i = 0; i < sizeof hooks / sizeof hooks[0]; i++) {
		const int n = patch_import(xex_header, *hooks[i].original, hooks[i].hook);
		xsdk_plugin_log("vegaslink: hooked %s in %d place(s)", hooks[i].name, n);
		if (!n && hooks[i].required)
			missing++;
	}
	return missing ? -1 : 1;
}

/* ------------------------------------------------------------ the relay */

static int open_relay_socket(void)
{
	static uint8_t params[13] = { 13, 0x01 /* BYPASS_SECURITY */, 4, 2, 16, 16 };
	static uint8_t wsadata[400];
	uint32_t caller = XNCALLER_SYSAPP;
	typedef int32_t (*fn_socket)(uint32_t, int32_t, int32_t, int32_t);
	typedef int32_t (*fn_setsockopt)(uint32_t, int32_t, int32_t, int32_t, const void *, int32_t);
	typedef int32_t (*fn_ioctl)(uint32_t, int32_t, int32_t, uint32_t *);
	typedef int32_t (*fn_xnet_startup)(uint32_t, const uint8_t *);
	const fn_xnet_startup xnet_startup = (fn_xnet_startup)resolve("xam.xex", 0x033);
	const fn_socket make = (fn_socket)resolve("xam.xex", 0x003);
	const fn_setsockopt set = (fn_setsockopt)resolve("xam.xex", 0x007);
	const fn_ioctl ioctl = (fn_ioctl)resolve("xam.xex", 0x006);
	if (!xnet_startup || !make || !set || !ioctl || !wsa_startup_ex)
		return 0;
	int32_t r = xnet_startup(caller, params);
	if (r == 0)
		r = wsa_startup_ex(caller, 0x0202, wsadata, 2);
	xsdk_plugin_log("vegaslink: network start as a system app: %d", (int)r);
	relay_socket = make(caller, X_AF_INET, X_SOCK_DGRAM, X_IPPROTO_UDP);
	if (relay_socket < 0) {
		xsdk_plugin_log("vegaslink: socket() failed");
		return 0;
	}
	const uint32_t on = 1;
	if (set(caller, relay_socket, X_SOL_SOCKET, X_SO_MARKINSECURE, &on, sizeof on) != 0)
		xsdk_plugin_log("vegaslink: marking the relay socket insecure failed");
	uint32_t non_blocking = 1;
	ioctl(caller, relay_socket, X_FIONBIO, &non_blocking);
	return 1;
}

/* The relay's name, looked up with XAM's own DNS (XNetDnsLookup / XNetDnsRelease, xam 0x43 / 0x44) without
 * holding up the loop: started, then polled. Looked up again every 5 minutes, so moving the server only takes
 * a change to its DNS record; while it can't be found, tried every 30 s and the relay is left alone. */
/* (XNDNS: xsdk/kernel.h - status, WSAEINPROGRESS 10036 while it runs; count; addresses) */
enum { DNS_PENDING = 10036, DNS_TIMEOUT_MS = 15000, DNS_AGAIN_MS = 300000, DNS_RETRY_MS = 30000 };
typedef int32_t (*fn_dns_lookup)(uint32_t, const char *, HANDLE, XNDNS **);
typedef int32_t (*fn_dns_release)(uint32_t, XNDNS *);
static XNDNS *dns;
static uint32_t dns_started, dns_next;

static void dns_tick(void)
{
	static fn_dns_lookup lookup;
	static fn_dns_release release;
	if (!relay_name[0])
		return;
	if (!lookup) {
		lookup = (fn_dns_lookup)resolve("xam.xex", 0x043);
		release = (fn_dns_release)resolve("xam.xex", 0x044);
		if (!lookup || !release) {
			xsdk_plugin_log("vegaslink: no XNetDnsLookup - put the relay's IP address in relay.txt");
			relay_name[0] = 0;
			return;
		}
	}
	const uint32_t now = now_ms();
	if (!dns) {
		if ((int32_t)(now - dns_next) < 0)
			return;
		XNDNS *started = NULL;
		const int32_t r = lookup(XNCALLER_SYSAPP, relay_name, 0, &started);
		if (r != 0 || !started) {
			xsdk_plugin_log("vegaslink: looking up %s failed to start (%d)", relay_name, (int)r);
			dns_next = now + DNS_RETRY_MS;
			return;
		}
		dns = started;
		dns_started = now;
		return;
	}
	const int32_t status = dns->status;
	if (status == DNS_PENDING && now - dns_started < DNS_TIMEOUT_MS)
		return;
	if (status == 0 && dns->count > 0) {
		const uint32_t addr = dns->addresses[0];
		if (addr != relay.addr) {
			char ip[16];
			ip_text(addr, ip);
			xsdk_plugin_log("vegaslink: the relay %s is %s", relay_name, ip);
			RtlEnterCriticalSection(&lock);
			relay.addr = addr;
			RtlLeaveCriticalSection(&lock);
		}
		dns_next = now + DNS_AGAIN_MS;
	} else {
		xsdk_plugin_log("vegaslink: couldn't look up %s (%d)%s; trying again in 30 s", relay_name, (int)status,
			relay.addr ? ", keeping the last address" : "");
		dns_next = now + DNS_RETRY_MS;
	}
	release(XNCALLER_SYSAPP, dns);
	dns = NULL;
}

static void poll_relay(void)
{
	static uint8_t buffer[1600];
	for (int guard = 0; guard < 256; guard++) {
		SOCKADDR_IN from;
		int32_t from_length = sizeof from;
		const int32_t n =
			real_recvfrom(XNCALLER_SYSAPP, relay_socket, buffer, sizeof buffer, 0, &from, &from_length);
		if (n <= 0)
			break;
		if (from.addr != relay.addr || from.port != relay.port)
			continue;
		RtlEnterCriticalSection(&lock);
		xbx_host_on_relay_packet(&host, buffer, n);
		RtlLeaveCriticalSection(&lock);
	}
}

static void set_host_address(void)
{
	typedef uint32_t (*fn_title_xnaddr)(uint32_t, XNADDR *);
	const fn_title_xnaddr get = (fn_title_xnaddr)resolve("xam.xex", 0x049);
	XNADDR x;
	memset(&x, 0, sizeof x);
	if (!get || get(XNCALLER_TITLE, &x) == 0 /* PENDING */ || !x.address)
		return;
	char ip[16];
	ip_text(x.address, ip);
	RtlEnterCriticalSection(&lock);
	xbx_host_set_ina(&host, ip);
	RtlLeaveCriticalSection(&lock);
	static uint32_t logged;
	if (logged != x.address) {
		logged = x.address;
		xsdk_plugin_log("vegaslink: this console is %s", ip);
	}
}

/* ------------------------------------------------------------ the plugin */

void plugin_main(HANDLE module)
{
	(void)module;
	static char key[128], relay_text[64], secret[72];
	xsdk_plugin_log_open(LOG_PATH);
	/* Above the game's threads: on its hardware thread, a busy game otherwise starves the relay loop for seconds at a
	   time, the relay misses its hellos and drops the host. (r13 is the processor control region; its current thread
	   at 0x100: xsdk src/thread.c.) */
	{
		uint32_t pcr;
		__asm__ volatile("mr %0, 13" : "=r"(pcr));
		void *const self = (void *)(uintptr_t)*(volatile uint32_t *)(uintptr_t)(pcr + 0x100);
		const int32_t old = KeSetBasePriorityThread(self, 15);
		xsdk_plugin_log("vegaslink: plugin thread priority %d -> 15", (int)old);
	}
	xsdk_plugin_log("vegaslink: plugin loaded (build " __DATE__ " " __TIME__ ")");
	RtlInitializeCriticalSection(&lock);
	if (!read_config("key.txt", key, sizeof key) || !read_config("relay.txt", relay_text, sizeof relay_text) ||
		!parse_relay(relay_text, &relay)) {
		xsdk_plugin_log("vegaslink: need Hdd:\\vegaslink\\key.txt and relay.txt (A.B.C.D:PORT or NAME:PORT); not running");
		return;
	}
	const int have_secret = read_config("secret.txt", secret, sizeof secret);
	if (!resolve_all()) {
		xsdk_plugin_log("vegaslink: missing kernel or XAM exports; not running");
		return;
	}
	xbx_platform platform;
	memset(&platform, 0, sizeof platform);
	platform.send_relay = plat_send_relay;
	platform.inject = plat_inject;
	platform.now_ms = plat_now;
	platform.unix_time = plat_unix_time;
	platform.peer_event = plat_peer_event;
	platform.log = plat_log;

	HANDLE hooked_title = 0;
	int tries = 0;
	uint32_t last_tick = 0, last_stats = 0, last_address = 0;
	for (;;) {
		const HANDLE title = *XexExecutableModuleHandle;
		const uint32_t id = title_id();
		if (title != hooked_title && id == VEGAS_TITLE_ID) {
			if (hooked_title)
				active = 0;
			const int r = install_hooks(title);
			if (r == 1 || (r == -1 && ++tries > 100)) {
				hooked_title = title; /* (or given up on: it stays unhooked until it's started again) */
				tries = 0;
				if (r == 1) {
					RtlEnterCriticalSection(&lock);
					xbx_host_init(&host, &platform, key, VADDR_BASE, VEGAS_TITLE_ID, now_ms() | 1, 0, MAX_PEERS);
					if (have_secret)
						xbx_host_set_secret(&host, secret);
					memset(peers, 0, sizeof peers);
					party_info_ptr = 0;
					memset(party_reported, 0, sizeof party_reported);
					qos_len = 0;
					memset(&attr, 0, sizeof attr);
					attr_reported = attr_serial;
					qos_reported = qos_serial;
					memset(ports, 0, sizeof ports);
					queue_head = queue_count = 0;
					RtlLeaveCriticalSection(&lock);
					if (relay_socket < 0 && !open_relay_socket()) {
						xsdk_plugin_log("vegaslink: no socket to the relay; not hosting");
					} else {
						char ip[16];
						ip_text(relay.addr, ip);
						xsdk_plugin_log("vegaslink: hosting for PCs through the relay %s:%u",
							relay_name[0] ? relay_name : ip, relay.port);
						dns_next = now_ms(); /* (a name: looked up now) */
						active = 1;
					}
				} else {
					xsdk_plugin_log("vegaslink: the game's imports didn't match; not hosting");
				}
			}
			sleep_ms(50);
			continue;
		}
		if (id != VEGAS_TITLE_ID && hooked_title) {
			active = 0; /* the title, and its hooks, are gone */
			hooked_title = 0;
			xsdk_plugin_log("vegaslink: the game closed");
		}
		if (!active) {
			sleep_ms(250);
			continue;
		}
		dns_tick();
		poll_relay();
		update_party();
		const uint32_t now = now_ms();
		if (now - last_address >= 10000) {
			set_host_address();
			last_address = now;
		}
		if (now - last_tick >= 1000) {
			RtlEnterCriticalSection(&lock);
			xbx_host_tick(&host);
			RtlLeaveCriticalSection(&lock);
			last_tick = now;
		}
		if (now - last_stats >= 30000) {
			xsdk_plugin_log("vegaslink: %d PC(s); relay in %u out %u dropped %u; game sends %u recvs %u",
				xbx_host_peer_count(&host), (unsigned)host.stat_in, (unsigned)host.stat_out,
				(unsigned)host.stat_drop, (unsigned)stat_hooked_sends, (unsigned)stat_hooked_recvs);
			if (filter.total[XBXF_SIZE] + filter.total[XBXF_SHAPE] + filter.total[XBXF_FLOOD] + filter.total[XBXF_BLOCKED])
				xsdk_plugin_log("vegaslink: filter: %u passed; dropped %u wrong size, %u malformed, %u flood, %u from blocked PCs",
					(unsigned)filter.total[XBXF_PASS], (unsigned)filter.total[XBXF_SIZE], (unsigned)filter.total[XBXF_SHAPE],
					(unsigned)filter.total[XBXF_FLOOD], (unsigned)filter.total[XBXF_BLOCKED]);
			last_stats = now;
		}
		sleep_ms(2);
	}
}
