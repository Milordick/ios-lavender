/*
 * SweetBaseband: the way from iOS's CommCenter to the modem.
 *
 * CommCenter speaks QMI over a PCI link (libPCITransport). Here the modem is part of the chip and its services are
 * reached through the kernel (SweetBaseband user client, kernel 0341). This library is inserted into CommCenter by the
 * kernel (0342; launchd drops DYLD_ variables) and takes the place of the transport's create function. It turns the QMUX frames of the PCI link into plain
 * QMI messages and back:
 *
 *   QMUX    01, u16 length, u8 flags, u8 service, u8 client, then the message
 *   kernel  client = k << 8 | service, then the message; k is the QMUX client number here
 *
 * Service 0 (QMUX control: client numbers, versions) does not exist in this modem and is answered here.
 *
 * Texts and calls go out only if /private/var/sweet-radio-send exists: iOS sends texts of its own accord (to register
 * the number with Apple), and those can cost money. Contents and numbers are never logged.
 */
#include <IOKit/IOKitLib.h>
#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SEND_OK     "/private/var/sweet-radio-send"
#define MAX_MSG     8192
#define LINKS       8

typedef void (*done_fn)(void *buf);
struct transport {                              /* 0x58 bytes, filled in by ...Create */
    int (*write)(struct transport *t, const void *buf, uint32_t len, uint32_t *done, uint32_t n, uint32_t ms, done_fn cb);
    void *unused[5];
    int (*free)(struct transport *t);           /* +0x30 */
    void *unused2[3];
    uint64_t link;                              /* +0x50 */
};
struct params {
    uint32_t interface;                         /* +0x00 */
    uint8_t unused[0x2c];
    void (^read)(int status, void *data, uint32_t len);     /* +0x30, frees data */
    void (^error)(int status);                  /* +0x38 */
    void *unused2;
    dispatch_queue_t queue;                     /* +0x48 */
    uint32_t extra;
};
_Static_assert(sizeof(struct transport) == 0x58 && __builtin_offsetof(struct transport, free) == 0x30, "transport");
_Static_assert(__builtin_offsetof(struct params, read) == 0x30 && __builtin_offsetof(struct params, queue) == 0x48, "params");

extern int TelephonyBasebandPCITransportCreate(struct transport *t, struct params *p);
extern int should_boot(void) __asm__("__ZN12capabilities2bb3abm10shouldBootEv");        /* libBasebandCapabilities */
extern int has_trailer(void) __asm__("__ZN12capabilities2bb3ipc25supportsIPMetadataTrailerEv");
/* ApplePDPHelper: Apple's driver for its data interfaces, which is not here */
extern void *pdp_instance(void) __asm__("__ZN23ApplePDPHelperInterface11getInstanceEv");
extern int files_create(void) __asm__("_BBUFSServerCreate");
extern int files_start(void) __asm__("_BBUFSServerStart");
extern int files_flush(void) __asm__("_BBUFSServerFlush");
extern int files_flushing(void) __asm__("_BBUFSServerFlushInProgress");
extern int files_stop(void) __asm__("_BBUFSServerStop");
extern int pdp_register(void *me, void *handler) __asm__("__ZN23ApplePDPHelperInterface23registerHandlerInternalEPNS_7HandlerE");
extern void pdp_construct(void *me) __asm__("__ZN23ApplePDPHelperInterfaceC1Ev");

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t conn;
static struct link {
    int used, muxed;
    uint32_t interface;
    uint16_t channel;                           /* of the 0xBEEF framing, if the router uses it */
    void (^read)(int, void *, uint32_t);
    dispatch_queue_t queue;
} links[LINKS];
static int8_t owner[256][16];                   /* service, k -> link + 1 */

static void say(const char *f, ...)
{
    char line[256];
    va_list a;
    va_start(a, f);
    int n = vsnprintf(line, sizeof(line), f, a);
    va_end(a);
    if (n > 0) {
        write(2, line, n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
    }
}

static char show[2048];                         /* see LOG_ON below */
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

/* a message for CommCenter, in a QMUX frame; the lock is held */
static void deliver(int l, uint8_t svc, uint8_t client, const uint8_t *m, uint32_t len)
{
    struct link *k = &links[l];
    uint32_t mux = k->muxed ? 8 : 0, total = mux + 6 + len + (k->muxed ? 1 : 0);
    uint8_t *b = malloc(total);
    if (!k->used || b == NULL) {
        free(b);
        return;
    }
    if (mux) {
        put16(b, 0xbeef);
        put16(b + 2, k->channel);
        put16(b + 4, 6 + len);
        put16(b + 6, 0);
        b[total - 1] = 0xa5;
    }
    uint8_t *q = b + mux;
    q[0] = 1;
    put16(q + 1, 5 + len);
    q[3] = 0x80;
    q[4] = svc;
    q[5] = client;
    memcpy(q + 6, m, len);
    void (^read)(int, void *, uint32_t) = k->read;
    dispatch_async(k->queue, ^{ read(0, b, total); });
}

static int kernel_send(uint32_t client, const void *m, uint32_t len)
{
    uint64_t c = client;
    kern_return_t e = kIOReturnNoSpace;
    for (int i = 0; i < 50 && e == kIOReturnNoSpace; i++) {
        e = IOConnectCallMethod(conn, 0, &c, 1, m, len, NULL, NULL, NULL, NULL);
        if (e == kIOReturnNoSpace) {
            usleep(2000);
        }
    }
    if (e) {
        say("SweetBaseband: service %#x: send failed: %#x\n", client & 0xff, e);
    }
    return e == 0;
}

/* with the log on: the shape of a message. Contents only of what names no one: sessions, slots, card states */
static void shape(const char *way, const uint8_t *m, uint32_t len)
{
    char out[300];
    size_t n = 0;
    if (show[0] == 0 || len < 7) {
        return;
    }
    uint16_t msg = get16(m + 3);
    int states = msg == 0x2f || msg == 0x32;    /* card status */
    for (uint32_t i = 7; i + 3 <= len && n + 40 < sizeof(out); i += 3u + get16(m + i + 1)) {
        uint32_t l = get16(m + i + 1);
        n += (size_t)snprintf(out + n, sizeof(out) - n, " %x/%u", m[i], l);
        uint32_t some = states ? 24 : m[0] == 0 && m[i] == 1 ? 2 : m[i] == 2 && m[0] == 2 ? 4 : 0;
        for (uint32_t k = 0; k < some && k < l && i + 3 + k < len && n + 4 < sizeof(out); k++) {
            n += (size_t)snprintf(out + n, sizeof(out) - n, "%c%02x", k ? '.' : '=', m[i + 3 + k]);
        }
    }
    out[n] = 0;
    say("SweetBaseband: to %s %#x:%s\n", way, msg, out);
}

/*
 * The phone has two SIM slots, this iPhone one: it looks at the first only. So it is told of one slot, the one the
 * modem took its primary SIM from (or else the first with a card in it), and the slots it names are translated.
 */
static int sim_slot;                            /* 0: the first */

/* card status, answer or news: leaves the one slot; returns the new length */
static uint32_t sim_one_slot(uint8_t *m, uint32_t len)
{
    uint8_t *t = NULL, one[512];
    uint32_t tl = 0, at[8], end[8], n = 0;
    for (uint32_t i = 7; i + 3 <= len; i += 3u + get16(m + i + 1)) {
        if (m[i] == 0x10 && i + 3 + get16(m + i + 1) <= len) {
            t = m + i + 3;
            tl = get16(m + i + 1);
        }
    }
    if (t == NULL || tl < 9 || t[8] < 2 || t[8] > 8) {
        return len;
    }
    n = t[8];
    uint32_t p = 9;
    int with_card = -1;
    for (uint32_t s = 0; s < n; s++) {          /* five bytes and the number of applications, then those */
        at[s] = p;
        if (p + 6 > tl) {
            return len;
        }
        if (t[p] == 1 && with_card < 0) {
            with_card = (int)s;
        }
        uint32_t apps = t[p + 5];
        p += 6;
        while (apps-- != 0) {
            if (p + 7 > tl || p + 7 + t[p + 6] + 7 > tl) {
                return len;
            }
            p += 7u + t[p + 6] + 7;
        }
        end[s] = p;
    }
    uint32_t chosen = t[1] < n ? t[1] : with_card >= 0 ? (uint32_t)with_card : 0;
    if (sim_slot != (int)chosen) {
        say("SweetBaseband: the SIM is in slot %u of %u\n", chosen + 1, n);
        sim_slot = (int)chosen;
    }
    /* the message again, in place: it only gets shorter */
    uint32_t w = 7;
    for (uint32_t i = 7, l; i + 3 <= len; i += 3 + l) {
        l = get16(m + i + 1);
        if (i + 3 + l > len || l > sizeof(one)) {
            return len;
        }
        uint8_t type = m[i], *v = m + i + 3;
        uint32_t o = l;
        memcpy(one, v, l);
        if (v == t) {
            for (int k = 0; k < 8; k += 2) {    /* application and slot of the four sessions */
                if (v[k + 1] == chosen) {
                    one[k + 1] = 0;
                } else {
                    one[k] = one[k + 1] = 0xff;
                }
            }
            one[8] = 1;
            o = 9 + end[chosen] - at[chosen];
            memcpy(one + 9, v + at[chosen], end[chosen] - at[chosen]);
        } else if (l > 1 && v[0] == n && (l - 1) % n == 0) {        /* another list with one entry for each slot */
            uint32_t e = (l - 1) / n;
            one[0] = 1;
            memcpy(one + 1, v + 1 + chosen * e, e);
            o = 1 + e;
        }
        m[w] = type;
        put16(m + w + 1, o);
        /* what comes next is not touched: w never passes i */
        memcpy(m + w + 3, one, o);
        w += 3 + o;
    }
    put16(m + 5, w - 7);
    return w;
}

/* a request: the slot, or the session of a slot, it names */
static void sim_request(uint8_t *m, uint32_t len)
{
    uint16_t msg = get16(m + 3);
    int session = msg == 0x20 || msg == 0x21 || msg == 0x22 || msg == 0x23 || msg == 0x24 || (msg >= 0x25 && msg <= 0x29) ||
        msg == 0x2a || msg == 0x2b || msg == 0x2c || msg == 0x34;
    int slot = msg == 0x30 || msg == 0x31 || msg == 0x3b || msg == 0x3f || msg == 0x41 || msg == 0x42;
    if (sim_slot != 1) {
        return;                                 /* the first; and only two have session numbers */
    }
    for (uint32_t i = 7; i + 4 <= len; i += 3u + get16(m + i + 1)) {
        uint8_t *v = m + i + 3;
        if (session && m[i] == 1 && (v[0] == 4 || v[0] == 6 || v[0] == 8)) {
            v[0]++;                             /* card, application or channel in slot 1: in slot 2 */
        }
        if (((slot && m[i] == 1) || (msg == 0x38 && m[i] == 0x10)) && v[0] == 1) {
            v[0] = 2;
        }
    }
}

/*
 * Who the SIM is. On an iPhone CommCenter is told by the activation service, out of the record Apple's servers made
 * for that phone; this phone has none, and without it iOS never looks for the carrier's settings, and texts stay off.
 * So the few files that say it are remembered as the card answers iOS's own requests. Kept in memory, never logged.
 */
static struct { uint16_t file; uint32_t asked, len; uint8_t data[64]; } sim_files[] = {
    { 0x6f07, 0, 0, { 0 } }, { 0x2fe2, 0, 0, { 0 } }, { 0x6fad, 0, 0, { 0 } }, { 0x6f3e, 0, 0, { 0 } }, { 0x6f3f, 0, 0, { 0 } },
};
enum { SIM_IMSI, SIM_ICCID, SIM_AD, SIM_GID1, SIM_GID2, SIM_FILES };

/* the lock is held in both */
static void sim_file_asked(uint8_t client, const uint8_t *m, uint32_t len)
{
    for (uint32_t i = 7; i + 5 <= len; i += 3u + get16(m + i + 1)) {
        for (int k = 0; m[i] == 2 && k < SIM_FILES; k++) {
            if (get16(m + i + 3) == sim_files[k].file) {
                sim_files[k].asked = 1u << 31 | (uint32_t)client << 16 | get16(m + 1);
            }
        }
    }
}

static void sim_file_answer(uint8_t client, const uint8_t *m, uint32_t len)
{
    for (int k = 0; k < SIM_FILES; k++) {
        if (sim_files[k].asked != (1u << 31 | (uint32_t)client << 16 | get16(m + 1))) {
            continue;
        }
        sim_files[k].asked = sim_files[k].len = 0;
        for (uint32_t i = 7; i + 5 <= len; i += 3u + get16(m + i + 1)) {
            uint32_t n = get16(m + i + 3);
            if (m[i] == 0x11 && n <= sizeof(sim_files[k].data) && i + 5 + n <= len) {
                memcpy(sim_files[k].data, m + i + 5, n);
                sim_files[k].len = n;
            }
        }
    }
}

static void put_text(CFMutableDictionaryRef d, CFStringRef key, const char *text)
{
    CFStringRef v = text[0] ? CFStringCreateWithCString(NULL, text, kCFStringEncodingASCII) : NULL;
    if (v != NULL) {
        CFDictionarySetValue(d, key, v);
        CFRelease(v);
    }
}

/* two digits in a byte, the low one first */
static void sim_digits(int k, uint32_t from, char *out, size_t size)
{
    size_t n = 0;
    for (uint32_t i = from; i < sim_files[k].len * 2 && n + 1 < size; i++) {
        uint8_t v = i & 1 ? sim_files[k].data[i / 2] >> 4 : sim_files[k].data[i / 2] & 15;
        if (v > 9) {
            break;
        }
        out[n++] = (char)('0' + v);
    }
    out[n] = 0;
}

static CFDictionaryRef sim_carrier_info(void)
{
    char imsi[20], iccid[24], code[8], gid[2][2 * 64 + 1], path[128];
    pthread_mutex_lock(&lock);
    sim_digits(SIM_IMSI, 3, imsi, sizeof(imsi));        /* after the length and the parity */
    sim_digits(SIM_ICCID, 0, iccid, sizeof(iccid));
    uint32_t mnc = sim_files[SIM_AD].len >= 4 ? sim_files[SIM_AD].data[3] & 15 : 0;
    for (int g = 0; g < 2; g++) {
        uint32_t n = sim_files[SIM_GID1 + g].len;
        while (n != 0 && sim_files[SIM_GID1 + g].data[n - 1] == 0xff) {
            n--;
        }
        gid[g][0] = 0;
        for (uint32_t i = 0; i < n; i++) {
            snprintf(gid[g] + 2 * i, 3, "%02X", sim_files[SIM_GID1 + g].data[i]);
        }
    }
    pthread_mutex_unlock(&lock);
    if (strlen(imsi) < 6) {
        return NULL;
    }
    if (mnc != 2 && mnc != 3) {                 /* an old card does not say: the code iOS has a carrier for */
        snprintf(path, sizeof(path), "/System/Library/Carrier Bundles/iPhone/%.5s", imsi);
        int two = access(path, F_OK) == 0;
        snprintf(path, sizeof(path), "/System/Library/Carrier Bundles/iPhone/%.6s", imsi);
        mnc = !two && access(path, F_OK) == 0 ? 3 : 2;
    }
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (d != NULL) {
        put_text(d, CFSTR("InternationalMobileSubscriberIdentity"), imsi);
        put_text(d, CFSTR("IntegratedCircuitCardIdentity"), iccid);
        snprintf(code, sizeof(code), "%.3s", imsi);
        put_text(d, CFSTR("MCC"), code);
        snprintf(code, sizeof(code), "%.*s", (int)mnc, imsi + 3);
        put_text(d, CFSTR("MNC"), code);
        put_text(d, CFSTR("GID1"), gid[0]);
        put_text(d, CFSTR("GID2"), gid[1]);
    }
    return d;
}

/* CommCenter's own function, in a page of its own: its first four instructions, then on to the rest of it */
extern char carrier_info_rest[];
__asm__(".text\n .p2align 14\n _carrier_info_rest: nop\n nop\n nop\n nop\n ldr x16, 1f\n br x16\n 1: .quad 0\n .p2align 14\n");

typedef void carrier_info_fn(void *, uint32_t, CFDictionaryRef *, CFDictionaryRef *, void *, uint32_t, uint32_t, void *);
static void carrier_info(void *self, uint32_t kind, CFDictionaryRef *who, CFDictionaryRef *activation, void *radio, uint32_t again, uint32_t slot, void *done)
{
    CFDictionaryRef ours = NULL, nothing = NULL;
    if (kind == 1 && slot == 1 && who != NULL && *who == NULL) {        /* the SIM's carrier */
        /* asked for when the radio finds a network, which can be before the card is read: up to 3 s for that */
        for (int i = 0, there = 0; i < 60 && !there; i++) {
            pthread_mutex_lock(&lock);
            there = sim_files[SIM_IMSI].len != 0 && sim_files[SIM_ICCID].len != 0;
            pthread_mutex_unlock(&lock);
            if (!there) {
                usleep(50000);
            }
        }
        ours = sim_carrier_info();
    }
    if (ours != NULL) {
        say("SweetBaseband: the carrier's settings go by the SIM card\n");
        who = &ours;
        /* The SIM's home network is taken from there only if there are details of an activation too, whatever they
         * say. There are none: an empty list. Without it iOS takes every network for a foreign one (roaming). */
        if (activation == NULL || *activation == NULL) {
            nothing = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            activation = &nothing;
        }
    }
    ((carrier_info_fn *)(void *)carrier_info_rest)(self, kind, who, activation, radio, again, slot, done);
    if (ours != NULL) {
        CFRelease(ours);
    }
    if (nothing != NULL) {
        CFRelease(nothing);
    }
}

/* does the modem have this service? asked anew for one not seen yet, as they come up one after another */
static int modem_has(uint8_t svc)
{
    static uint8_t known[256];
    if (!known[svc]) {
        uint32_t list[4 * 128];
        size_t size = sizeof(list);
        if (IOConnectCallMethod(conn, 2, NULL, 0, NULL, 0, NULL, NULL, list, &size) == 0) {
            for (size_t i = 0; i + 4 <= size / 4; i += 4) {
                if (list[i] < 256) {
                    known[list[i]] = 1;
                }
            }
        }
    }
    return known[svc];
}

/*
 * Data. iOS names only the channel for a connection. This modem also wants the port the channels are on (the IPA),
 * opened (service 0x2f) and with a packet format (0x1a: raw IP, QMAP both ways) before any channel is bound. That
 * is done once, by a client of our own; bindings that come earlier wait for it.
 */
#define OURS 15u                                /* our client number in those two services, and for the SIM (0xb) */
static const uint8_t data_port[8] = { 4, 0, 0, 0, 1, 0, 0, 0 };       /* embedded, interface 1 */
static struct { uint32_t len; uint8_t client, m[64]; } binds[16];
static int binds_n, data_ready;
static volatile int data_answer;                /* 1: the answer to our request came */

static uint32_t put_tlv(uint8_t *m, uint32_t at, uint8_t type, const void *v, uint32_t len)
{
    m[at] = type;
    put16(m + at + 1, len);
    memcpy(m + at + 3, v, len);
    put16(m + 5, at + 3 + len - 7);
    return at + 3 + len;
}

static uint32_t put_tlv32(uint8_t *m, uint32_t at, uint8_t type, uint32_t v) { return put_tlv(m, at, type, &v, 4); }

/* the lock is held */
static void data_ask(uint8_t svc, const uint8_t *m, uint32_t len)
{
    data_answer = 0;
    (void)kernel_send(OURS << 8 | svc, m, len);
    for (int i = 0; i < 100 && !data_answer; i++) {
        pthread_mutex_unlock(&lock);
        usleep(20000);
        pthread_mutex_lock(&lock);
    }
}

static void *data_setup(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    while (!modem_has(0x2f) || !modem_has(0x1a) || !modem_has(1)) {
        pthread_mutex_unlock(&lock);
        usleep(200000);
        pthread_mutex_lock(&lock);
    }
    uint8_t m[128] = { 0, 1, 0, 0x20, 0 }, port[17] = { 1 };
    static const uint32_t pipes[2] = { 4, 5 };  /* of the IPA: to the modem, from it */
    memcpy(port + 1, data_port, 8);
    memcpy(port + 9, pipes, 8);
    data_ask(0x2f, m, put_tlv(m, 7, 0x11, port, sizeof(port)));
    m[1] = 2;
    uint32_t n = put_tlv(m, 7, 0x10, "", 1);    /* no QoS headers */
    n = put_tlv32(m, n, 0x11, 2);               /* raw IP */
    n = put_tlv32(m, n, 0x12, 5);               /* QMAP to the modem, */
    n = put_tlv32(m, n, 0x13, 5);               /* and from it: */
    n = put_tlv32(m, n, 0x15, 1);               /* one packet at a time */
    n = put_tlv32(m, n, 0x16, 1504);
    data_ask(0x1a, m, put_tlv(m, n, 0x17, data_port, 8));
    data_ready = 1;
    say("SweetBaseband: the data port is set up, %d bindings waited\n", binds_n);
    for (int i = 0; i < binds_n; i++) {
        (void)kernel_send((uint32_t)binds[i].client << 8 | 1, binds[i].m, binds[i].len);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

/*
 * After a start the modem has no primary SIM, and iOS does not choose one: on an iPhone the only slot is it. So this
 * does: the first application for a phone network (SIM or USIM) on any card, found in the card status. Looked at
 * again whenever the modem says that there is none.
 */
static uint8_t sim_reply[1024];
static uint32_t sim_reply_len;                  /* 0: not here yet */
static dispatch_semaphore_t sim_look;

/* card status, before it is changed for iOS: is there a primary SIM? */
static int sim_primary(const uint8_t *m, uint32_t len)
{
    for (uint32_t i = 7; i + 5 <= len; i += 3u + get16(m + i + 1)) {
        if (m[i] == 0x10) {
            return get16(m + i + 3) != 0xffff;
        }
    }
    return -1;
}

/* the lock is held; the answer's length, 0 without one */
static uint32_t sim_ask(const uint8_t *m, uint32_t len)
{
    sim_reply_len = 0;
    (void)kernel_send(OURS << 8 | 0xb, m, len);
    for (int i = 0; i < 250 && sim_reply_len == 0; i++) {
        pthread_mutex_unlock(&lock);
        usleep(20000);
        pthread_mutex_lock(&lock);
    }
    return sim_reply_len;
}

/* writes the request that makes the first SIM found the primary one; 0: no SIM */
static uint32_t sim_first(const uint8_t *m, uint32_t len, uint8_t *out, uint32_t *slot)
{
    for (uint32_t i = 7; i + 3 <= len; i += 3u + get16(m + i + 1)) {
        const uint8_t *v = m + i + 3;
        uint32_t l = get16(m + i + 1), p = 9;
        if (m[i] != 0x10 || i + 3 + l > len || l < 9) {
            continue;
        }
        for (uint32_t s = 0; s < v[8] && p + 6 <= l; s++) {
            uint32_t apps = v[p + 5];
            p += 6;
            while (apps-- != 0) {
                if (p + 7 > l || p + 7 + v[p + 6] + 7 > l) {
                    return 0;
                }
                uint32_t id = v[p + 6];
                if ((v[p] == 1 || v[p] == 2) && id <= 32) {
                    uint8_t what[34] = { (uint8_t)(s + 1), (uint8_t)id };
                    static const uint8_t first[2] = { 0, 1 };       /* session: primary, phone network; activate */
                    memcpy(what + 2, v + p + 7, id);
                    *slot = s + 1;
                    return put_tlv(out, put_tlv(out, 7, 1, first, 2), 0x10, what, 2 + id);
                }
                p += 7 + id + 7;
            }
        }
    }
    return 0;
}

static void *sim_choose(void *arg)
{
    uint16_t id = 0;
    (void)arg;
    for (;;) {
        for (int tries = 0; tries < 60; tries++) {      /* two minutes: the card comes up after the modem */
            uint8_t ask[64] = { 0 }, status[sizeof(sim_reply)];
            uint32_t slot = 0, n = 0;
            int have = -1;
            pthread_mutex_lock(&lock);
            if (modem_has(0xb)) {
                put16(ask + 1, ++id);
                put16(ask + 3, 0x2f);
                n = sim_ask(ask, 7);
                memcpy(status, sim_reply, n);
                have = n ? sim_primary(status, n) : -1;
                if (have == 0 && (n = sim_first(status, n, ask, &slot)) != 0) {
                    put16(ask + 1, ++id);
                    put16(ask + 3, 0x38);
                    uint32_t a = sim_ask(ask, n);
                    say("SweetBaseband: no primary SIM: slot %u asked for, %s\n", slot,
                        a < 14 ? "no answer" : get16(sim_reply + 10) ? "refused" : "ok");
                }
            }
            pthread_mutex_unlock(&lock);
            if (have == 1) {
                break;
            }
            sleep(2);
        }
        dispatch_semaphore_wait(sim_look, DISPATCH_TIME_FOREVER);
    }
    return NULL;
}

/* a binding from iOS, completed; the lock is held */
static int data_bind(uint8_t client, const uint8_t *m, uint32_t len)
{
    uint8_t channel = 0, b[64];
    for (uint32_t i = 7; i + 4 <= len; i += 3u + get16(m + i + 1)) {
        if (m[i] == 0x10) {
            return 0;                           /* names a port itself */
        }
        channel = m[i] == 0x11 ? m[i + 3] : channel;
    }
    memcpy(b, m, 7);
    uint32_t n = put_tlv(b, 7, 0x10, data_port, 8);
    n = put_tlv(b, n, 0x11, &channel, 1);
    n = put_tlv32(b, n, 0x13, 1);
    say("SweetBaseband: data client %u: channel %u\n", client, channel);
    if (data_ready) {
        return kernel_send((uint32_t)client << 8 | 1, b, n);
    }
    if (binds_n == (int)(sizeof(binds) / sizeof(binds[0]))) {
        return 0;
    }
    binds[binds_n].client = client;
    binds[binds_n].len = n;
    memcpy(binds[binds_n++].m, b, n);
    return 1;
}

/* QMUX control; the lock is held */
static void control(int l, uint8_t client, const uint8_t *m, uint32_t len)
{
    uint8_t r[1024] = { 1, 0 };                 /* a response */
    uint32_t n = 6, err = 0;
    if (len < 6) {
        return;
    }
    uint16_t msg = get16(m + 2);
    const uint8_t *v = NULL;                    /* TLV 1 */
    uint32_t vl = 0;
    for (uint32_t i = 6; i + 3 <= len; i += 3 + get16(m + i + 1)) {
        if (m[i] == 1 && i + 3 + get16(m + i + 1) <= len) {
            v = m + i + 3;
            vl = get16(m + i + 1);
        }
    }
    r[1] = m[1];
    put16(r + 2, msg);
    n += 7;                                     /* room for the result */
    switch (msg) {
    case 0x21: {                                /* versions: major, minor = the two bytes of the instance */
        uint32_t s[4 * 64];
        size_t size = sizeof(s);
        uint32_t count = 0, at = n;
        if (IOConnectCallMethod(conn, 2, NULL, 0, NULL, 0, NULL, NULL, s, &size) != 0) {
            size = 0;
        }
        n += 4;
        for (uint32_t i = 0; i < size / 16; i++) {
            if (s[4 * i] == 0 || s[4 * i] > 0xff || n + 5 > sizeof(r)) {
                continue;
            }
            r[n] = (uint8_t)s[4 * i];
            put16(r + n + 1, s[4 * i + 1] & 0xff);
            put16(r + n + 3, s[4 * i + 1] >> 8 & 0xff);
            n += 5;
            count++;
        }
        r[at] = 1;
        put16(r + at + 1, n - at - 3);
        r[at + 3] = (uint8_t)count;
        break;
    }
    case 0x22: {                                /* a client number */
        int k = 15;
        if (vl < 1) {
            err = 0x11;
            break;
        }
        if (v[0] == 6 && !modem_has(6)) {
            err = 0x1f;                         /* invalid service type */
            break;
        }
        if (v[0] == 0xb) {
            k = 14;                             /* 15 there is ours (sim_choose) */
        }
        while (k > 0 && owner[v[0]][k]) {
            k--;
        }
        if (k == 0) {
            err = 5;                            /* client ids exhausted */
            break;
        }
        owner[v[0]][k] = (int8_t)(l + 1);
        r[n] = 1;
        put16(r + n + 1, 2);
        r[n + 3] = v[0];
        r[n + 4] = (uint8_t)k;
        n += 5;
        say("SweetBaseband: interface %u: service %#x client %d\n", links[l].interface, v[0], k);
        break;
    }
    case 0x23:                                  /* it goes back */
        if (vl < 2 || v[1] > 15 || owner[v[0]][v[1]] != l + 1) {
            err = 0x29;                         /* invalid client id */
            break;
        }
        owner[v[0]][v[1]] = 0;
        kernel_send((uint32_t)v[1] << 8 | v[0], NULL, 0);
        r[n] = 1;
        put16(r + n + 1, 2);
        r[n + 3] = v[0];
        r[n + 4] = v[1];
        n += 5;
        break;
    case 0x27:                                  /* sync: a new start */
        for (int s = 0; s < 256; s++) {
            for (int k = 1; k < 16; k++) {
                if (owner[s][k] == l + 1) {
                    owner[s][k] = 0;
                    kernel_send((uint32_t)k << 8 | (uint32_t)s, NULL, 0);
                }
            }
        }
        break;
    default:
        say("SweetBaseband: control message %#x: answered as done\n", msg);
        break;
    }
    r[6] = 2;
    put16(r + 7, 4);
    put16(r + 9, err ? 1 : 0);
    put16(r + 11, err);
    put16(r + 4, n - 6);
    deliver(l, 0, client, r, n);
}

/* may this go out? texts: raw send, send from memory (not the "got it" for one that came, 0x37); calls: dial */
/*
 * "Set broadcast activation" with 0: no emergency alerts by cell broadcast (the carrier's bundle has none). The
 * modem refuses it, alerts being off already, and iOS then never calls texts ready. Such a refusal is told as
 * done. A request to turn them on gets the modem's own answer. The lock is held in both.
 */
static uint32_t alerts_off[4], alerts_n;        /* client << 16 | transaction, + 1 << 31 */
static void alerts_asked(uint8_t client, const uint8_t *m, uint32_t len)
{
    for (uint32_t i = 7; i + 5 <= len; i += 3u + get16(m + i + 1)) {
        if (m[i] == 1 && get16(m + i + 1) == 2 && m[i + 4] == 0) {
            alerts_off[alerts_n++ % 4] = 1u << 31 | (uint32_t)client << 16 | get16(m + 1);
        }
    }
}

static void alerts_answer(uint8_t client, uint8_t *m, uint32_t len)
{
    uint32_t id = 1u << 31 | (uint32_t)client << 16 | get16(m + 1);
    for (int k = 0; k < 4; k++) {
        if (alerts_off[k] == id) {
            alerts_off[k] = 0;
            for (uint32_t i = 7; i + 7 <= len; i += 3u + get16(m + i + 1)) {
                if (m[i] == 2 && get16(m + i + 1) == 4) {
                    memset(m + i + 3, 0, 4);
                }
            }
        }
    }
}

static int held_back(uint8_t svc, const uint8_t *m, uint32_t len)
{
    uint16_t msg = len >= 7 ? get16(m + 3) : 0;
    return svc == 5 && (msg == 0x20 || msg == 0x42) && access(SEND_OK, F_OK) != 0;
}

static int frame(int l, const uint8_t *q, uint32_t len)
{
    if (len < 6 || q[0] != 1 || (uint32_t)get16(q + 1) + 1 > len) {
        say("SweetBaseband: not a QMUX frame, %u bytes, first %#x\n", len, len ? q[0] : 0);
        return 0;
    }
    uint8_t svc = q[4], client = q[5];
    const uint8_t *m = q + 6;
    len = (uint32_t)get16(q + 1) - 5;
    if (svc == 0) {
        control(l, client, m, len);
        return 1;
    }
    if (client > 15 || owner[svc][client] != l + 1 || len < 7) {
        say("SweetBaseband: service %#x: client %u is not known\n", svc, client);
        return 0;
    }
    if (svc == 9) {                             /* which messages, never what is in them */
        say("SweetBaseband: voice/%u, asks %#x, %u bytes\n", client, get16(m + 3), len);
        if ((get16(m + 3) == 0x44 || get16(m + 3) == 3) && len >= 11) {        /* which SIM, and what to tell */
            say("SweetBaseband:   %02x = %02x\n", m[7], m[10]);
        }
    }
    if (held_back(svc, m, len)) {
        uint8_t r[14] = { 2, m[1], m[2], m[3], m[4], 7, 0, 2, 4, 0, 1, 0, 0x52, 0 };    /* access denied */
        say("SweetBaseband: a text was held back (no %s)\n", SEND_OK);
        deliver(l, svc, client, r, sizeof(r));
        return 1;
    }
    if (svc == 9 && get16(m + 3) == 0x44) {
        /* "Only this SIM's calls": bound after the modem was told which SIM slot is the primary one, a client hears of no
         * call; without a binding it hears of them all, and there is one SIM. */
        uint8_t r[14] = { 2, m[1], m[2], m[3], m[4], 7, 0, 2, 4, 0, 0, 0, 0, 0 };
        (void)kernel_send((uint32_t)client << 8 | svc, NULL, 0);        /* nor one left from the number's last user */
        deliver(l, svc, client, r, sizeof(r));
        return 1;
    }
    /* The numbers from 0xe0 on are for each maker's own services. Apple's are not in this modem, and what it has
     * under the same numbers is something else. The same answer for a service it does not have at all. */
    if (svc == 0xb) {
        static uint8_t copy[MAX_MSG];
        shape("SIM, asks", m, len);
        if (len <= sizeof(copy)) {
            memcpy(copy, m, len);
            sim_request(copy, len);
            if (get16(copy + 3) == 0x20) {
                sim_file_asked(client, copy, len);
            }
            m = copy;
        }
    }
    if (svc == 1 || svc == 0x1a || svc == 0x2f) {      /* data: requests only, the answers hold addresses */
        char what[20];
        snprintf(what, sizeof(what), "data %x/%u, asks", svc, client);
        shape(what, m, len);
    }
    if (svc == 5 && show[0] != 0) {             /* texts: the shape; contents of "tell me" (1) and "where to" (0x32) */
        uint16_t msg = get16(m + 3);
        shape("texts, asks", m, len);
        for (uint32_t i = 7; (msg == 1 || msg == 0x32) && i < len && i < 47; i += 8) {
            uint8_t b[8] = { 0 };
            memcpy(b, m + i, len - i < 8 ? len - i : 8);
            say("SweetBaseband:   %02x %02x %02x %02x %02x %02x %02x %02x\n", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        }
    }
    if (svc == 5 && get16(m + 3) == 0x3c) {
        alerts_asked(client, m, len);
    }
    int sent = svc == 1 && get16(m + 3) == 0xa2 && len < 40 && data_bind(client, m, len);
    sent = sent || (svc < 0xe0 && modem_has(svc) && kernel_send((uint32_t)client << 8 | svc, m, len));
    if (!sent) {
        if (show[0] != 0) {
            char what[8];
            snprintf(what, sizeof(what), "%x/%u", svc, client);
            shape(what, m, len);
        }
        int activation = 0;
        uint8_t r[14] = { 2, m[1], m[2], m[3], m[4], 7, 0, 2, 4, 0, 1, 0, 0x5e, 0 };    /* not supported */
        if (get16(m + 3) == 0) {                /* "forget my settings": there are none */
            r[10] = r[12] = 0;
        } else if (svc == 0xe2 && get16(m + 3) == 0xb00c) {     /* tell me about activation: yes */
            r[10] = r[12] = 0;
            activation = 1;
        } else if (svc == 6) {
            /* positioning: locationd resets the whole modem on "not supported", and accepts "no effect" */
            r[12] = 0x1a;
        } else if (svc < 0xe0) {
            say("SweetBaseband: service %#x message %#x: not in this modem\n", svc, get16(m + 3));
        }
        deliver(l, svc, client, r, sizeof(r));
        if (activation) {
            /* An iPhone's modem is locked until Apple's ticket activates it. This one is not an iPhone's and has no
             * such lock, so there is nothing to activate: state 0 is activated, and 2 in 0x4f is provisioned. */
            static const uint8_t open[] = { 4, 0, 0, 0x0c, 0xb0, 8, 0, 1, 1, 0, 0, 0x4f, 1, 0, 2 };
            deliver(l, svc, client, open, sizeof(open));
        }
    }
    return 1;
}

static int sweet_write(struct transport *t, const void *buf, uint32_t len, uint32_t *done, uint32_t n, uint32_t ms, done_fn cb)
{
    const uint8_t *p = buf;
    int l = (int)t->link, ok = 0;
    (void)n;
    (void)ms;
    pthread_mutex_lock(&lock);
    if (l >= 0 && l < LINKS && links[l].used) {
        if (len > 9 && get16(p) == 0xbeef && (uint32_t)get16(p + 4) + 9 <= len) {
            links[l].muxed = 1;
            links[l].channel = get16(p + 2);
            ok = frame(l, p + 8, get16(p + 4));
        } else {
            ok = frame(l, p, len);
        }
    }
    pthread_mutex_unlock(&lock);
    if (done != NULL) {
        *done = ok ? len : 0;
    }
    if (cb != NULL) {
        cb((void *)(uintptr_t)buf);             /* the router's own release of the buffer */
    }
    return ok;
}

static int sweet_free(struct transport *t)
{
    int l = (int)t->link;
    pthread_mutex_lock(&lock);
    if (l >= 0 && l < LINKS && links[l].used) {
        say("SweetBaseband: interface %u closed\n", links[l].interface);
        for (int s = 0; s < 256; s++) {
            for (int k = 1; k < 16; k++) {
                if (owner[s][k] == l + 1) {
                    owner[s][k] = 0;
                    kernel_send((uint32_t)k << 8 | (uint32_t)s, NULL, 0);
                }
            }
        }
        links[l].used = 0;
        Block_release(links[l].read);
        dispatch_release(links[l].queue);
    }
    pthread_mutex_unlock(&lock);
    return 1;
}

/*
 * The sound of calls: the kernel connects the earpiece or speaker and the microphone with the modem's voice while a
 * call is talking. The modem's messages say when: every call's state is in them (3: talking). The name of the
 * modem's voice session depends on the modem: a file can name another one.
 */
#define VOICE_NAME  "/private/var/sweet-radio-voice"
static _Atomic uint32_t call_flags;             /* 1 talking, 2 the microphone is off */
static void *call_sound(void *arg)
{
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    char name[20] = "11C05000";
    (void)arg;
    pthread_mutex_lock(&one);
    FILE *f = fopen(VOICE_NAME, "r");
    if (f != NULL) {
        char l[20] = "";
        if (fgets(l, sizeof(l), f) != NULL && l[strcspn(l, "\r\n")] != 0) {
            l[strcspn(l, "\r\n")] = 0;
            strlcpy(name, l, sizeof(name));
        }
        fclose(f);
    }
    kern_return_t e = 0;
    for (int i = 0; i < 40; i++) {              /* the last call's sound may still be on its way out */
        uint64_t c = call_flags;
        e = IOConnectCallMethod(conn, 3, &c, 1, name, sizeof(name), NULL, NULL, NULL, NULL);
        if (e != kIOReturnBusy) {
            say("SweetBaseband: call sound %s, microphone %s: %#x\n", c & 1 ? "on" : "off", c & 2 ? "off" : "on", e);
            break;
        }
        usleep(100000);
    }
    pthread_mutex_unlock(&one);
    return NULL;
}

static void call_change(uint32_t flags)
{
    pthread_t t;
    if (atomic_exchange(&call_flags, flags) != flags && pthread_create(&t, NULL, call_sound, NULL) == 0) {
        pthread_detach(t);
    }
}

static void call_states(const uint8_t *m, uint32_t total)
{
    uint8_t want = m[0] == 4 ? 1 : 0x10;
    uint32_t on = 0;
    for (uint32_t i = 7; i + 3 <= total; i += 3u + get16(m + i + 1)) {
        uint32_t len = get16(m + i + 1);
        if (m[i] != want || len == 0 || i + 3 + len > total) {
            continue;
        }
        for (uint32_t c = 0; c < m[i + 3] && 1 + 7 * (c + 1) <= len; c++) {
            uint8_t state = m[i + 4 + 7 * c + 1];       /* seven bytes a call: its number in the modem, its state, ... */
            on |= state == 3 || state == 4 || state == 5;       /* talking; or ours goes out: the network's ringing tone */
        }
    }
    call_change(on ? (call_flags & 2) | 1 : 0); /* a new call starts with its microphone on */
}

static void *reader(void *arg)
{
    static uint8_t m[MAX_MSG];
    uint64_t in[3] = { ~0u, 0, 0 }, out[4];
    uint32_t outs = 4;
    size_t size = sizeof(m);
    (void)arg;
    pthread_setname_np("SweetBaseband");
    /* only what comes from now on */
    uint32_t seq = IOConnectCallMethod(conn, 1, in, 3, NULL, 0, out, &outs, m, &size) == 0 ? (uint32_t)out[1] : 0;
    for (;;) {
        in[0] = seq;
        in[1] = 0;
        in[2] = 5000;
        outs = 4;
        size = 4096;                            /* larger answers would need a memory descriptor in the kernel */
        kern_return_t e = IOConnectCallMethod(conn, 1, in, 3, NULL, 0, out, &outs, m, &size);
        if (e != 0) {
            say("SweetBaseband: receive: %#x\n", e);
            sleep(1);
            continue;
        }
        uint32_t total = (uint32_t)out[3], have = (uint32_t)size;
        if (out[0] >= out[1] || total == 0) {
            continue;                           /* nothing yet */
        }
        while (have != 0 && have < total && total <= sizeof(m)) {
            in[0] = out[0];
            in[1] = have;
            in[2] = 0;
            outs = 4;
            size = total - have > 4096 ? 4096 : total - have;
            if (IOConnectCallMethod(conn, 1, in, 3, NULL, 0, out, &outs, m + have, &size) != 0 || size == 0 || out[0] != in[0]) {
                break;
            }
            have += (uint32_t)size;
        }
        if ((uint32_t)out[0] != seq) {
            say("SweetBaseband: %u messages lost\n", (uint32_t)out[0] - seq);
        }
        seq = (uint32_t)out[0] + 1;
        uint32_t svc = out[2] & 0xff, k = out[2] >> 8 & 0xf;
        if (have != total) {
            say("SweetBaseband: service %#x: a message of %u bytes was cut\n", svc, total);
            continue;
        }
        if (svc == 0xb && k == OURS) {
            pthread_mutex_lock(&lock);
            if (m[0] == 2 && total <= sizeof(sim_reply)) {
                memcpy(sim_reply, m, total);
                sim_reply_len = total;
            }
            pthread_mutex_unlock(&lock);
            continue;
        }
        if (svc == 0xb && m[0] == 4 && get16(m + 3) == 0x32 && sim_primary(m, total) == 0) {
            dispatch_semaphore_signal(sim_look);
        }
        if (svc == 0xb && k != 0) {
            shape(m[0] == 2 ? "SIM, answers" : "SIM, tells", m, total);
            if ((m[0] == 2 && get16(m + 3) == 0x2f) || (m[0] == 4 && get16(m + 3) == 0x32)) {
                total = sim_one_slot(m, total);
                shape("SIM, shown as", m, total);
            }
        }
        if (svc == 5 && m[0] == 4) {            /* never what is in it */
            say("SweetBaseband: texts, tells %#x: %u bytes, client %u\n", get16(m + 3), total, k);
        }
        if (svc == 9) {
            uint16_t bad = 0;
            for (uint32_t i = 7; m[0] == 2 && i + 7 <= total; i += 3u + get16(m + i + 1)) {
                if (m[i] == 2) {
                    bad = get16(m + i + 5);
                    break;
                }
            }
            say("SweetBaseband: voice/%u, %s %#x, %u bytes, error %#x%s\n", k, m[0] == 4 ? "tells" : "answers", get16(m + 3), total, bad,
                k != 0 && owner[svc][k] ? "" : ", for all or nobody");
        }
        if (svc == 9 && ((m[0] == 4 && get16(m + 3) == 0x2e) || (m[0] == 2 && get16(m + 3) == 0x2f))) {
            call_states(m, total);
        }
        /* requests the modem refused: numbers only */
        for (uint32_t i = 7; m[0] == 2 && i + 7 <= total; i += 3u + get16(m + i + 1)) {
            if (m[i] == 2 && get16(m + i + 3) != 0) {
                say("SweetBaseband: service %#x message %#x: refused, %#x\n", svc, get16(m + 3), get16(m + i + 5));
            }
            if (m[i] == 2) {
                break;
            }
        }
        pthread_mutex_lock(&lock);
        if (k == OURS && (svc == 0x2f || svc == 0x1a) && m[0] == 2) {
            data_answer = 1;
            pthread_mutex_unlock(&lock);
            continue;
        }
        if (svc == 1 && k != 0 && m[0] == 2 && get16(m + 1) >= 0xff00) {
            pthread_mutex_unlock(&lock);        /* the answer to the next one */
            continue;
        }
        if (svc == 1 && k != 0 && m[0] == 2 && get16(m + 3) == 0xa2) {
            /* a binding puts the client on the modem's other SIM: back to the primary one */
            uint8_t sim[16] = { 0, (uint8_t)k, 0xff, 0xaf, 0 };
            (void)kernel_send(k << 8 | 1, sim, put_tlv32(sim, 7, 1, 1));
        }
        if (svc == 0xb && m[0] == 2 && get16(m + 3) == 0x20) {
            sim_file_answer((uint8_t)k, m, total);
        }
        if (svc == 5 && m[0] == 2 && get16(m + 3) == 0x3c) {
            alerts_answer((uint8_t)k, m, total);
        }
        if (k != 0 && owner[svc][k]) {
            deliver(owner[svc][k] - 1, (uint8_t)svc, (uint8_t)k, m, total);
        }
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

static int open_kernel(void)
{
    pthread_t th;
    if (conn != 0) {
        return 1;
    }
    io_service_t s = IOServiceGetMatchingService(0, IOServiceMatching("SweetBaseband"));
    kern_return_t e = s ? IOServiceOpen(s, mach_task_self(), 0, &conn) : kIOReturnNotFound;
    if (s) {
        IOObjectRelease(s);
    }
    if (e != 0) {
        conn = 0;
        say("SweetBaseband: no kernel service: %#x\n", e);
        return 0;
    }
    sim_look = dispatch_semaphore_create(0);
    pthread_create(&th, NULL, reader, NULL);
    pthread_detach(th);
    pthread_create(&th, NULL, data_setup, NULL);
    pthread_detach(th);
    pthread_create(&th, NULL, sim_choose, NULL);
    pthread_detach(th);
    return 1;
}

/*
 * The channel for the modem's files, which on an iPhone come from here. Ours come from the kernel (its "rmtfs"), so
 * the channel is open and silent, and Apple's file server has nothing to do.
 */
static int idle_call(void) { return 0; }
static int idle_free(struct transport *t) { (void)t; return 1; }
static int files_yes(void) { return 1; }

/*
 * "Save the modem's files": CommCenter calls this again as soon as it returns, for as long as the file server runs. On
 * an iPhone it waits until the modem has something to save. An answer at once kept 1.7 cores busy all the time. The wait
 * has an end, so that a save somebody asked for is reported done before CommCenter gives up on it.
 */
#define FILES_WAIT_S 5
static pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t files_change = PTHREAD_COND_INITIALIZER;
static int files_stopped;

static int files_running(int run)
{
    pthread_mutex_lock(&files_lock);
    files_stopped = !run;
    pthread_cond_broadcast(&files_change);
    pthread_mutex_unlock(&files_lock);
    return 1;
}

static int files_do_start(void) { return files_running(1); }
static int files_do_stop(void) { return files_running(0); }

static int files_do_flush(void)
{
    struct timespec end;
    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_sec += FILES_WAIT_S;
    pthread_mutex_lock(&files_lock);
    while (!files_stopped && pthread_cond_timedwait(&files_change, &files_lock, &end) == 0) {
    }
    pthread_mutex_unlock(&files_lock);
    return 1;
}

static int sweet_create(struct transport *t, struct params *p)
{
    int l = 0;
    if (t == NULL || p == NULL) {
        return 0;
    }
    if (p->read == NULL) {
        void **f = (void **)t;
        memset(t, 0, sizeof(*t));
        for (int i = 0; i < 6; i++) {
            f[i] = (void *)idle_call;
        }
        t->free = idle_free;
        t->link = LINKS;                        /* none */
        say("SweetBaseband: interface %u open, silent\n", p->interface);
        return 1;
    }
    memset(t, 0, sizeof(*t));
    pthread_mutex_lock(&lock);
    while (l < LINKS && links[l].used) {
        l++;
    }
    if (l == LINKS || !open_kernel()) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    memset(&links[l], 0, sizeof(links[l]));
    links[l].interface = p->interface;
    links[l].read = Block_copy(p->read);
    /* in order, one at a time, also when the given queue is a concurrent one */
    links[l].queue = dispatch_queue_create_with_target("SweetBaseband", DISPATCH_QUEUE_SERIAL, p->queue);
    links[l].used = 1;
    t->write = sweet_write;
    t->free = sweet_free;
    t->link = (uint64_t)l;
    pthread_mutex_unlock(&lock);
    say("SweetBaseband: interface %u open\n", p->interface);
    return 1;
}

/* news of the PCI link: there is none. An empty shared pointer (returned through x8), which the caller knows as
 * "could not create"; Apple's own function crashes without the device */
extern void pci_listener(void) __asm__("__ZN3pci5event8Listener6createEN8dispatch5blockIU13block_pointerFvNS0_4typeEONSt3__112basic_stringIcNS5_11char_traitsIcEENS5_9allocatorIcEEEEjEEEP11__CFRunLoop");
__attribute__((naked)) static void sweet_pci_listener(void)
{
    __asm__("stp xzr, xzr, [x8]\n ret");
}

/* the kernel has started the modem already: Apple's manager then goes straight to "ready" ("Faking bootup") */
static int sweet_should_boot(void)
{
    say("SweetBaseband: the modem runs already\n");
    /* a modem takes seconds to boot, and the part that opens the link listens for "booted" only after a while:
     * sooner, and it never hears of it */
    sleep(4);
    return 0;
}

/* our data path (IPA, QMAP) puts no such trailer on packets */
static int sweet_has_trailer(void) { return 0; }

/* Without the driver there is no object, and its users do not look; with one that has no driver open, every method
 * says so and returns false. */
static uint64_t pdp_object[128];
static void *sweet_pdp_instance(void) { return pdp_object; }
/* the one that asserts instead: its events never come */
static int sweet_pdp_register(void *me, void *handler) { (void)me; (void)handler; return 0; }

/*
 * With /private/var/sweet-radio-log there: what Apple's code logs, but only the format strings, never what is filled
 * in (numbers, SIM and cell identities). Each one at most three times. The lines of that file name the start of
 * formats whose values are shown too: for states and names of modules only.
 */

static int shown(const char *format)
{
    for (const char *l = show; *l != 0;) {
        size_t n = strcspn(l, "\n");
        if (n >= 6 && strncmp(l, format, n) == 0) {
            return 1;
        }
        l += n + (l[n] == '\n');
    }
    return 0;
}

/* the values of a log call: flags, count, then type, size and bytes of each */
static void show_values(const char *format, const uint8_t *b, uint32_t size)
{
    char out[400];
    size_t n = 0;
    uint32_t at = 2;
    for (int i = 0; size >= 2 && i < b[1] && at + 2 <= size && n < sizeof(out) - 1; i++) {
        uint32_t kind = b[at] >> 4, len = b[at + 1];
        if (at + 2 + len > size) {
            break;
        }
        uint64_t v = 0;
        memcpy(&v, b + at + 2, len < 8 ? len : 8);
        if (kind == 2 && len == 8) {
            n += (size_t)snprintf(out + n, sizeof(out) - n, " [%.160s]", v ? (const char *)v : "(null)");
        } else if (kind == 0) {
            n += (size_t)snprintf(out + n, sizeof(out) - n, " [%lld]", (long long)v);
        } else {
            n += (size_t)snprintf(out + n, sizeof(out) - n, " [?]");
        }
        at += 2 + len;
    }
    out[n < sizeof(out) ? n : sizeof(out) - 1] = 0;
    /* seven digits in a row can be a phone number, a SIM card or a subscriber: never shown */
    for (char *p = out; *p != 0;) {
        size_t d = strspn(p, "0123456789");
        if (d >= 7) {
            memset(p, '#', d);
        }
        p += d ? d : 1;
    }
    say("val %.60s:%s\n", format, out);
}

#define LOG_ON      "/private/var/sweet-radio-log"
extern void os_log_impl_(void) __asm__("__os_log_impl");
extern void os_log_error_(void) __asm__("__os_log_error_impl");
extern void os_log_fault_(void) __asm__("__os_log_fault_impl");
static void sweet_log(void *dso, void *log, uint8_t type, const char *format, uint8_t *buf, uint32_t size)
{
    static struct { const char *f; int n; } seen[4096];
    (void)dso; (void)log;
    if (format == NULL) {
        return;
    }
    if (shown(format)) {
        show_values(format, buf, size);
        return;
    }
    uint32_t i = (uint32_t)((uintptr_t)format * 0x9e3779b1u) >> 20;
    if (seen[i].f != format) {
        seen[i].f = format;
        seen[i].n = 0;
    }
    if (seen[i].n++ < 3) {
        say("fmt %d %s\n", type, format);
    }
}

/*
 * In the shared cache calls go straight to the function, not through a pointer, so dyld's interposing does not reach
 * them. The first four instructions of each function become a jump to ours, in this process's own copy of the page.
 */
static const struct { const void *new, *old; const char *name; } hooks[] = {
    { (const void *)sweet_create, (const void *)TelephonyBasebandPCITransportCreate, "transport" },
    { (const void *)sweet_should_boot, (const void *)should_boot, "boot" },
    { (const void *)sweet_pci_listener, (const void *)pci_listener, "pci events" },
    { (const void *)sweet_has_trailer, (const void *)has_trailer, "trailer" },
    { (const void *)sweet_pdp_instance, (const void *)pdp_instance, "pdp helper" },
    { (const void *)sweet_pdp_register, (const void *)pdp_register, "pdp events" },
    { (const void *)files_yes, (const void *)files_create, "files create" },
    { (const void *)files_do_start, (const void *)files_start, "files start" },
    { (const void *)files_do_flush, (const void *)files_flush, "files flush" },
    { (const void *)files_do_stop, (const void *)files_stop, "files stop" },
    { (const void *)idle_call, (const void *)files_flushing, "files flushing" },
};

static int hook(const void *old, const void *new)
{
    struct { uint32_t ldr, br; uint64_t to; } __attribute__((packed)) jump = { 0x58000050, 0xd61f0200, (uint64_t)new };     /* ldr x16, 8; br x16 */
    vm_address_t a = (vm_address_t)old, page = a & ~(vm_address_t)(vm_page_size - 1);
    vm_size_t size = ((a + sizeof(jump) - 1) & ~(vm_address_t)(vm_page_size - 1)) + vm_page_size - page;
    kern_return_t e = vm_protect(mach_task_self(), page, size, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (e == 0) {
        memcpy((void *)a, &jump, sizeof(jump));
        e = vm_protect(mach_task_self(), page, size, 0, VM_PROT_READ | VM_PROT_EXECUTE);
        sys_icache_invalidate((void *)a, sizeof(jump));
    }
    return e;
}

/*
 * "Does the modem need an activation?" An iPhone's does: Apple locks it, and mobile internet stays shut until Apple's
 * ticket is there. This phone's modem has no such lock and there is no ticket for it, so the answer is no.
 * CommCenter asks its class ActivationController, by the virtual method in slot 10.
 */
static uint32_t activation_needed(void *self __attribute__((unused)))
{
    return 0;
}

static const uint64_t *find_word(const struct mach_header_64 *h, uint64_t value, const uint64_t *after)
{
    static const char *const segments[] = { "__DATA_CONST", "__DATA" };
    for (int s = 0; s < 2; s++) {
        unsigned long size = 0;
        const uint64_t *w = (const uint64_t *)(const void *)getsegmentdata(h, segments[s], &size), *end = w + size / 8;
        if (w == NULL || (after != NULL && after >= end)) {
            continue;
        }
        for (const uint64_t *q = after != NULL && after >= w ? after + 1 : w; q < end; q++) {
            if ((*q & ~(1ull << 63)) == value) {        /* the top bit of a class name's address is a mark */
                return q;
            }
        }
    }
    return NULL;
}

/* puts ours in a slot of a class's method table; "name" starts with a zero byte and the name's length */
static int hook_method(const char *name, size_t len, int index, void *ours, uint64_t *old)
{
    int n = 0, e = -1;
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const struct mach_header_64 *h = (const struct mach_header_64 *)_dyld_get_image_header(i);
        unsigned long size = 0, text = 0;
        if (h == NULL || h->filetype != MH_EXECUTE) {
            continue;
        }
        const char *t = (const char *)getsegmentdata(h, "__TEXT", &size);
        const char *found = t != NULL ? memmem(t, size, name, len) : NULL;
        const uint64_t *type = found != NULL ? find_word(h, (uint64_t)found + 1, NULL) : NULL;
        const uint32_t *code = (const uint32_t *)getsectiondata(h, "__TEXT", "__text", &text);
        for (const uint64_t *v = NULL; type != NULL && (v = find_word(h, (uint64_t)(type - 1), v)) != NULL;) {
            /* the class's own table: "offset to the top" 0, the type, then the methods */
            uint64_t *slot = (uint64_t *)(uintptr_t)(v + 1 + index);
            if (v[-1] != 0 || *slot < (uint64_t)code || *slot >= (uint64_t)code + text) {
                continue;
            }
            vm_address_t page = (vm_address_t)slot & ~(vm_address_t)(vm_page_size - 1);
            n++;
            e = vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
            if (e == 0) {
                if (old != NULL) {
                    *old = *slot;
                }
                *slot = (uint64_t)ours;
                vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ);
            }
        }
    }
    return n == 1 && e == 0 ? 0 : n != 1 ? -n - 1 : e;
}

/* the Mute button: iOS's phone service tells its AudioRoutingController (slot 5); an iPhone's audio driver does the rest */
static void (*mute_before)(void *, uint32_t);
static void mute_set(void *self, uint32_t on)
{
    on &= 1;
    say("SweetBaseband: iOS: microphone %s\n", on ? "off" : "on");
    if (call_flags & 1) {
        call_change(1 | on << 1);
    }
    mute_before(self, on);
}

static void hook_methods(void)
{
    static const char activation[] = "\0" "20ActivationController", routing[] = "\0" "22AudioRoutingController";
    int e = hook_method(activation, sizeof(activation), 10, (void *)activation_needed, NULL);
    say("SweetBaseband: the modem needs no activation: %d\n", e);
    e = hook_method(routing, sizeof(routing), 5, (void *)mute_set, (uint64_t *)(void *)&mute_before);
    say("SweetBaseband: the Mute button: %d\n", e);
}

/* the function is found by what it does with its arguments; without exactly one such, nothing is changed */
static void hook_carrier_info(void)
{
    static const uint32_t like[] = { 0xd108c3ff, 0xaa0703f8, 0xaa0603fa, 0xaa0503f6 };    /* sub sp, sp, #0x230; mov x24, x7; x26, x6; x22, x5 */
    const uint32_t *found = NULL;
    int n = 0;
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const struct mach_header_64 *h = (const struct mach_header_64 *)_dyld_get_image_header(i);
        unsigned long size = 0;
        if (h == NULL || h->filetype != MH_EXECUTE) {
            continue;
        }
        const uint32_t *t = (const uint32_t *)getsectiondata(h, "__TEXT", "__text", &size);
        for (unsigned long k = 7; t != NULL && k + 4 <= size / 4; k++) {
            if (memcmp(t + k, like, sizeof(like)) == 0 && t[k - 7] == 0xa9ba6ffc) {     /* stp x28, x27, [sp, #-0x60]! */
                found = t + k - 7;
                n++;
            }
        }
    }
    vm_address_t page = (vm_address_t)carrier_info_rest;
    if (n != 1 || vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != 0) {
        say("SweetBaseband: carrier info: not hooked: %d found\n", n);
        return;
    }
    uint64_t rest = (uint64_t)(found + 4);
    memcpy(carrier_info_rest, found, 16);
    memcpy(carrier_info_rest + 24, &rest, sizeof(rest));
    vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ | VM_PROT_EXECUTE);
    sys_icache_invalidate(carrier_info_rest, 32);
    int e = hook(found, (const void *)carrier_info);
    if (e) {
        say("SweetBaseband: carrier info: not hooked: %d\n", e);
    }
}

__attribute__((constructor)) static void loaded(void)
{
    pdp_construct(pdp_object);
    for (size_t i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
        int e = hook(hooks[i].old, hooks[i].new);
        if (e) {
            say("SweetBaseband: %s: not hooked: %d\n", hooks[i].name, e);
        }
    }
    hook_carrier_info();
    hook_methods();
    int list = open(LOG_ON, O_RDONLY);
    if (list >= 0) {
        ssize_t got = read(list, show, sizeof(show) - 1);
        show[got > 0 ? got : 0] = 0;
        close(list);
        (void)hook((const void *)os_log_impl_, (const void *)sweet_log);
        (void)hook((const void *)os_log_error_, (const void *)sweet_log);
        (void)hook((const void *)os_log_fault_, (const void *)sweet_log);
    }
    say("SweetBaseband: loaded, trailer %d\n", has_trailer());
}
