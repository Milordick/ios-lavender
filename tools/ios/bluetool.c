/*
 * sweet-bluetool: takes BlueTool's place in launchd's jobs (Mach service com.apple.BlueTool, as root). bluetoothd asks it to run the
 * script "boot" or "init" before it talks to the chip; here that means: start the WCN3990 (qca_bt.h) over kernel 0363's socket, with
 * the phone's own firmware from /private/var/sweet-<name>, and leave the port in HCI mode. "bluetool test" does it once by hand.
 */
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <dispatch/dispatch.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include "qca_bt.h"

/* kernel control sockets; the iOS SDK leaves these out */
#ifndef CTLIOCGINFO
struct ctl_info { uint32_t ctl_id; char ctl_name[96]; };
struct sockaddr_ctl { uint8_t sc_len, sc_family; uint16_t ss_sysaddr; uint32_t sc_id, sc_unit, sc_reserved[5]; };
#define CTLIOCGINFO             _IOWR('N', 3, struct ctl_info)
#define SYSPROTO_CONTROL        2
#define AF_SYS_CONTROL          2
#endif
#ifndef XPC_TYPE_DICTIONARY
typedef void *xpc_object_t;
typedef void *xpc_connection_t;
extern const struct _xpc_type_s _xpc_type_dictionary, _xpc_type_connection;
#define XPC_TYPE_DICTIONARY     (&_xpc_type_dictionary)
#define XPC_TYPE_CONNECTION     (&_xpc_type_connection)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER 1
extern const struct _xpc_type_s *xpc_get_type(xpc_object_t);
extern const char *xpc_dictionary_get_string(xpc_object_t, const char *);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char *), xpc_dictionary_create_reply(xpc_object_t);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t), xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern xpc_connection_t xpc_dictionary_get_remote_connection(xpc_object_t);
extern xpc_connection_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t);
extern void xpc_connection_set_event_handler(xpc_connection_t, void (^)(xpc_object_t)), xpc_connection_resume(xpc_connection_t);
extern void xpc_connection_set_target_queue(xpc_connection_t, dispatch_queue_t), xpc_connection_send_message(xpc_connection_t, xpc_object_t);
extern void xpc_release(xpc_object_t);
#endif

enum { OPT_POWER = 1, OPT_SPEED, OPT_FLOW, OPT_MODE, OPT_DRAIN, OPT_STATE };
static int port = -1;
static struct qca_info chip;

static void
say(const char *l)
{
	printf("%s\n", l);
	fflush(stdout);
}

static int
opt(int o, int v)
{
	int r = setsockopt(port, SYSPROTO_CONTROL, o, &v, sizeof(v));
	if (r != 0) {
		printf("option %d = %d: error %d\n", o, v, errno);
	}
	return r;
}

static int
p_write(const void *b, int n)
{
	int v[8];
	socklen_t l = sizeof(v);
	for (int at = 0; at < n;) {
		ssize_t r = write(port, (const char *)b + at, (size_t)(n - at));
		if (r <= 0) {
			return -1;
		}
		at += (int)r;
	}
	return getsockopt(port, SYSPROTO_CONTROL, OPT_DRAIN, v, &l);
}

static int
p_read(void *b, int n, int ms)
{
	struct pollfd f = { port, POLLIN, 0 };
	int r = poll(&f, 1, ms);
	return r <= 0 ? r : (int)read(port, b, (size_t)n);
}

static int p_speed(int b) { return opt(OPT_SPEED, b); }
static void p_flow(int on) { opt(OPT_FLOW, on); }
static void p_sleep(int ms) { usleep((useconds_t)ms * 1000); }

static void *
p_file(const char *name, int *len)
{
	char path[100];
	struct stat st;
	snprintf(path, sizeof(path), "/private/var/sweet-%s", name);
	int f = open(path, O_RDONLY);
	if (f < 0) {
		return NULL;
	}
	void *b = fstat(f, &st) == 0 && st.st_size > 0 && st.st_size < 1 << 20 ? malloc((size_t)st.st_size) : NULL;
	*len = b == NULL ? 0 : (int)read(f, b, (size_t)st.st_size);
	close(f);
	return b;
}

static const struct qca_port qp = { p_write, p_read, p_speed, p_flow, p_sleep, p_file, say };

static int
port_open(void)
{
	struct ctl_info ci = { .ctl_name = "com.sweet.bluetooth" };
	port = socket(PF_SYSTEM, SOCK_STREAM, SYSPROTO_CONTROL);
	if (port < 0 || ioctl(port, CTLIOCGINFO, &ci) != 0) {
		printf("no Bluetooth socket in this kernel (%d)\n", errno);
		return -1;
	}
	struct sockaddr_ctl a = { .sc_len = sizeof(a), .sc_family = AF_SYSTEM, .ss_sysaddr = AF_SYS_CONTROL, .sc_id = ci.ctl_id };
	return connect(port, (struct sockaddr *)&a, sizeof(a));
}

/* the address the modem gave (kernel: TopazModem.cpp), as the chip wants it: last byte first. The speed too */
static int
from_tree(uint8_t *addr, int *baud)
{
	io_registry_entry_t e = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/bluetooth");
	uint8_t a[6] = { 0 };
	int ok = 0;
	if (e == 0) {
		return 0;
	}
	CFTypeRef d = IORegistryEntryCreateCFProperty(e, CFSTR("local-mac-address"), NULL, 0),
	    s = IORegistryEntryCreateCFProperty(e, CFSTR("transport-speed"), NULL, 0);
	if (d != NULL && CFGetTypeID(d) == CFDataGetTypeID() && CFDataGetLength(d) == 6) {
		CFDataGetBytes(d, CFRangeMake(0, 6), a);
	}
	if (s != NULL && CFGetTypeID(s) == CFDataGetTypeID() && CFDataGetLength(s) == 4) {
		CFDataGetBytes(s, CFRangeMake(0, 4), (UInt8 *)baud);
	}
	for (int i = 0; i < 6; i++) {
		addr[i] = a[5 - i];
		ok |= a[i];
	}
	if (d != NULL) {
		CFRelease(d);
	}
	if (s != NULL) {
		CFRelease(s);
	}
	IOObjectRelease(e);
	return ok != 0;
}

static int
chip_start(void)
{
	uint8_t addr[6];
	int baud = 115200, have, r = -1;
	for (int i = 0; !(have = from_tree(addr, &baud)) && i < 20; i++) {
		sleep(1);                               /* the modem is still starting */
	}
	printf("start: %d baud, address %s\n", baud, have ? "known" : "NOT known");
	if (port_open() == 0) {
		for (int k = 0; k < 2 && r != 0; k++) {
			r = opt(OPT_POWER, 1) != 0 ? -1 : qca_start(&qp, &chip, have ? addr : NULL, baud);
		}
		if (r == 0) {
			r = opt(OPT_MODE, 1);
		} else {
			opt(OPT_POWER, 0);
		}
	}
	if (port >= 0) {
		close(port);
	}
	port = -1;
	printf("start: %s\n", r == 0 ? "done" : "FAILED");
	fflush(stdout);
	if (r != 0) {
		sleep(5);               /* bluetoothd asks again at once, for ever */
	}
	return r;
}

static int
chip_stop(void)
{
	int r = port_open();
	if (r == 0 && opt(OPT_POWER, 1) == 0) {
		qca_stop(&qp);
		r = opt(OPT_POWER, 0);
	}
	close(port);
	port = -1;
	printf("stop: %d\n", r);
	return r;
}

static void
request(xpc_object_t m)
{
	if (xpc_get_type(m) != XPC_TYPE_DICTIONARY) {
		return;
	}
	const char *id = xpc_dictionary_get_string(m, "kMsgId"), *script = NULL;
	xpc_object_t a = xpc_dictionary_get_value(m, "kMsgArgs"), r;
	if (a != NULL && xpc_get_type(a) == XPC_TYPE_DICTIONARY) {
		script = xpc_dictionary_get_string(a, "script");
	}
	printf("asked: %s %s\n", id ? id : "?", script ? script : "-");
	int e = 0;
	if (id != NULL && script != NULL && strcmp(id, "RunBuiltinScript") == 0) {
		e = strcmp(script, "boot") == 0 || strcmp(script, "init") == 0 ? chip_start() : strcmp(script, "deepsleep") == 0 ? chip_stop() : 0;
	}
	fflush(stdout);
	if ((r = xpc_dictionary_create_reply(m)) == NULL) {
		return;
	}
	char fw[40];
	snprintf(fw, sizeof(fw), "WCN3990 %04x.%04x", chip.rom, chip.patch);
	xpc_dictionary_set_int64(r, "result", e == 0 ? 0 : 1);
	xpc_dictionary_set_string(r, "firmware", fw);
	xpc_dictionary_set_int64(r, "manufacturer", 0x1d);      /* Qualcomm, as the chip itself says */
	xpc_connection_send_message(xpc_dictionary_get_remote_connection(m), r);
	xpc_release(r);
}

int
main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "test") == 0) {
		return chip_start() == 0 ? 0 : 1;
	}
	struct stat st;
	if (fstat(STDOUT_FILENO, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 256 << 10) {
		(void)ftruncate(STDOUT_FILENO, 0);      /* the log, which launchd only appends to */
	}
	dispatch_queue_t q = dispatch_queue_create("bluetool", NULL);
	xpc_connection_t c = xpc_connection_create_mach_service("com.apple.BlueTool", q, XPC_CONNECTION_MACH_SERVICE_LISTENER);
	xpc_connection_set_event_handler(c, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) == XPC_TYPE_CONNECTION) {
			xpc_connection_set_target_queue((xpc_connection_t)peer, dispatch_get_global_queue(0, 0));
			xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t m) {
				static dispatch_once_t once;
				static dispatch_semaphore_t one;
				dispatch_once(&once, ^{ one = dispatch_semaphore_create(1); });
				dispatch_semaphore_wait(one, DISPATCH_TIME_FOREVER);
				request(m);
				dispatch_semaphore_signal(one);
			});
			xpc_connection_resume((xpc_connection_t)peer);
		}
	});
	xpc_connection_resume(c);
	dispatch_main();
}
