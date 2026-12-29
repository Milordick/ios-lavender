/*
 * sweet-camfix.dylib, in mediaserverd only (device tree: /baseband "sweet-inserted" and "sweet-var-mediaserverd").
 *
 * The camera's pictures are turned, cut and scaled for the screen by VideoToolbox's rotation session, which needs Apple's scaler
 * chip; there is none, and it has no other way. CMCapture reaches its functions through pointers: they get ones that do it here,
 * for 8-bit 4:2:0 pictures in two planes. Everything else still goes to VideoToolbox.
 *
 * The node for the small pictures of the filters wants a Metal filter object and uses it unchecked. This service has no Metal
 * device (with one, its portrait and depth parts abort: they know Apple's GPUs only), so the node's preparation is left out.
 *
 * The microphone's node fills gaps between packets with silence. It takes the gap as an unsigned number of clock ticks: a packet
 * a little early makes 2^64 less a few, which becomes negative nanoseconds with an iPhone's clock (125/3) and is ignored, but
 * 1.5e18 ns with a clock of 19.2 MHz (625/12): gigabytes of zeros were written. Its own switch turns the filling off.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <objc/runtime.h>
#include <unistd.h>
#include <fcntl.h>
#include <objc/message.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include "scale.h"

extern OSStatus VTPixelRotationSessionRotateSubImage(VTPixelRotationSessionRef, CVPixelBufferRef, CGRect, CVPixelBufferRef, CGRect);
extern kern_return_t mach_vm_protect(vm_map_t, mach_vm_address_t, mach_vm_size_t, boolean_t, vm_prot_t);

static OSStatus (*real_sub)(VTPixelRotationSessionRef, CVPixelBufferRef, CGRect, CVPixelBufferRef, CGRect);
static OSStatus (*real_all)(VTPixelRotationSessionRef, CVPixelBufferRef, CVPixelBufferRef);

static bool
two_planes(CVPixelBufferRef b)
{
	const OSType t = CVPixelBufferGetPixelFormatType(b);
	return t == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange || t == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

static bool
set(VTPixelRotationSessionRef s, CFStringRef key)
{
	CFTypeRef v = NULL;
	const bool on = VTSessionCopyProperty(s, key, NULL, &v) == 0 && v != NULL && CFEqual(v, kCFBooleanTrue);
	if (v != NULL) {
		CFRelease(v);
	}
	return on;
}

static int
angle(VTPixelRotationSessionRef s)
{
	CFTypeRef v = NULL;
	int a = 0;
	if (VTSessionCopyProperty(s, kVTPixelRotationPropertyKey_Rotation, NULL, &v) == 0 && v != NULL) {
		a = CFEqual(v, kVTRotation_CW90) ? 90 : CFEqual(v, kVTRotation_180) ? 180 : CFEqual(v, kVTRotation_CCW90) ? 270 : 0;
		CFRelease(v);
	}
	return a;
}

/* w x h points to t, in small squares: the next point of a line is dx bytes on in s, the next line dy */
static void
turn(uint8_t *t, size_t tstride, uint32_t w, uint32_t h, const uint8_t *s, ptrdiff_t dx, ptrdiff_t dy, uint32_t channels)
{
	enum { N = 32 };
	for (uint32_t Y = 0; Y < h; Y += N) {
		for (uint32_t X = 0; X < w; X += N) {
			const uint32_t x1 = X + N < w ? X + N : w, y1 = Y + N < h ? Y + N : h;
			for (uint32_t y = Y; y < y1; y++) {
				const uint8_t *p = s + (ptrdiff_t)y * dy + (ptrdiff_t)X * dx;
				if (channels == 1) {
					uint8_t *o = t + y * tstride;
					for (uint32_t x = X; x < x1; x++, p += dx) {
						o[x] = *p;
					}
				} else {
					uint16_t *o = (uint16_t *)(t + y * tstride);
					for (uint32_t x = X; x < x1; x++, p += dx) {
						o[x] = *(const uint16_t *)p;
					}
				}
			}
		}
	}
}

static bool
plane(CVPixelBufferRef src, CGRect from, CVPixelBufferRef dst, CGRect to, int turned, bool fh, bool fv, uint32_t n)
{
	static uint8_t *room;                           /* the turned part of the picture; used under the lock */
	static size_t room_size;
	const double q = n ? 0.5 : 1;                   /* the colours' plane is half as wide and high */
	const uint32_t channels = n + 1;
	const uint8_t *s = CVPixelBufferGetBaseAddressOfPlane(src, n);
	uint8_t *d = CVPixelBufferGetBaseAddressOfPlane(dst, n);
	const ptrdiff_t ss = (ptrdiff_t)CVPixelBufferGetBytesPerRowOfPlane(src, n);
	const size_t ds = CVPixelBufferGetBytesPerRowOfPlane(dst, n);
	const double sw = CVPixelBufferGetWidthOfPlane(src, n), sh = CVPixelBufferGetHeightOfPlane(src, n);
	const double dw = CVPixelBufferGetWidthOfPlane(dst, n), dh = CVPixelBufferGetHeightOfPlane(dst, n);
	const double l = from.origin.x * q, t = from.origin.y * q, r = l + from.size.width * q, b = t + from.size.height * q;
	const uint32_t X = (uint32_t)(to.origin.x * q), Y = (uint32_t)(to.origin.y * q);
	const uint32_t W = (uint32_t)(to.size.width * q), H = (uint32_t)(to.size.height * q);

	if (s == NULL || d == NULL || !(l >= 0 && t >= 0 && r <= sw && b <= sh) || W == 0 || H == 0 || X + W > dw || Y + H > dh) {
		return false;
	}
	const uint32_t L = (uint32_t)l, T = (uint32_t)t, R = (uint32_t)__builtin_ceil(r), B = (uint32_t)__builtin_ceil(b);
	const uint32_t cw = R - L, ch = B - T;
	const bool side = turned == 90 || turned == 270;
	const uint32_t w = side ? ch : cw, h = side ? cw : ch;
	const ptrdiff_t px = channels;
	/* where the turned picture's first point is, and the way along its lines and down */
	bool right = turned == 0 || turned == 270, down = turned == 0 || turned == 90;  /* of the source: columns and lines forward */
	if (side) {                                     /* along a line of the turned picture go the source's lines */
		down = turned == 270;
		right = turned == 90;
	}
	if (fh) {
		*(side ? &down : &right) ^= true;
	}
	if (fv) {
		*(side ? &right : &down) ^= true;
	}
	const uint8_t *first = s + (ptrdiff_t)(down ? T : B - 1) * ss + (ptrdiff_t)(right ? L : R - 1) * px;
	const ptrdiff_t column = right ? px : -px, row = down ? ss : -ss;
	const double before_x = right ? l - L : R - r, before_y = down ? t - T : B - b;
	const double cutx = side ? before_y : before_x, cuty = side ? before_x : before_y;
	const double kx = (side ? b - t : r - l) / W, ky = (side ? r - l : b - t) / H;
	const uint8_t *in = first;
	size_t stride = (size_t)ss;

	if (side || !right || !down) {
		stride = (w * channels + 63) & ~63ul;
		if (room_size < stride * h) {
			free(room);
			room = malloc(stride * h);
			room_size = room != NULL ? stride * h : 0;
		}
		if (room == NULL) {
			return false;
		}
		turn(room, stride, w, h, first, side ? row : column, side ? column : row, channels);
		in = room;
	}
	scale(d + Y * ds + X * channels, ds, W, H, in, stride, w, h, (int32_t)((cutx + kx / 2 - 0.5) * 65536),
	    (int32_t)((cuty + ky / 2 - 0.5) * 65536), (uint32_t)(kx * 65536), (uint32_t)(ky * 65536), channels);
	return true;
}

static OSStatus
rotate_sub(VTPixelRotationSessionRef s, CVPixelBufferRef src, CGRect from, CVPixelBufferRef dst, CGRect to)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static uint32_t count;
	bool done = false;

	if (s == NULL || src == NULL || dst == NULL || !two_planes(src) || CVPixelBufferGetPixelFormatType(src) != CVPixelBufferGetPixelFormatType(dst)) {
		return real_sub(s, src, from, dst, to);
	}
	const int turned = angle(s);
	const bool fh = set(s, kVTPixelRotationPropertyKey_FlipHorizontalOrientation), fv = set(s, kVTPixelRotationPropertyKey_FlipVerticalOrientation);
	const uint64_t t0 = mach_absolute_time();
	if (CVPixelBufferLockBaseAddress(src, kCVPixelBufferLock_ReadOnly) == 0) {
		if (CVPixelBufferLockBaseAddress(dst, 0) == 0) {
			pthread_mutex_lock(&lock);
			done = plane(src, from, dst, to, turned, fh, fv, 0) && plane(src, from, dst, to, turned, fh, fv, 1);
			pthread_mutex_unlock(&lock);
			CVPixelBufferUnlockBaseAddress(dst, 0);
		}
		CVPixelBufferUnlockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
	}
	if (!done) {
		return real_sub(s, src, from, dst, to);
	}
	CVBufferPropagateAttachments(src, dst);
	if (count++ % 300 == 0) {
		mach_timebase_info_data_t b;
		mach_timebase_info(&b);
		fprintf(stderr, "sweet-camfix: picture %u: %.0fx%.0f at %.0f,%.0f -> %.0fx%.0f, %d degrees, flips %d %d: %llu us\n", count,
		    from.size.width, from.size.height, from.origin.x, from.origin.y, to.size.width, to.size.height, turned, fh, fv,
		    (mach_absolute_time() - t0) * b.numer / b.denom / 1000);
	}
	return 0;
}

static OSStatus
rotate_all(VTPixelRotationSessionRef s, CVPixelBufferRef src, CVPixelBufferRef dst)
{
	if (s == NULL || src == NULL || dst == NULL || !two_planes(src) || CVPixelBufferGetPixelFormatType(src) != CVPixelBufferGetPixelFormatType(dst)) {
		return real_all(s, src, dst);
	}
	return rotate_sub(s, src, CGRectMake(0, 0, CVPixelBufferGetWidth(src), CVPixelBufferGetHeight(src)), dst,
	    CGRectMake(0, 0, CVPixelBufferGetWidth(dst), CVPixelBufferGetHeight(dst)));
}

static bool
point(uint64_t *slot, void *to)
{
	const mach_vm_address_t page = (uintptr_t)slot & ~(uintptr_t)(vm_page_size - 1);
	if (mach_vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != 0) {
		return false;
	}
	*slot = (uintptr_t)to;
	return true;
}

/* CMCapture's stubs (adrp x16, ldr x16, br x16) name the pointers they go through, wherever the shared cache has put those */
static void
loaded(const struct mach_header *mh, intptr_t slide)
{
	Dl_info info;
	(void)slide;
	if (dladdr(mh, &info) == 0 || info.dli_fname == NULL || strstr(info.dli_fname, "/CMCapture.framework/") == NULL) {
		return;
	}
	unsigned long n = 0;
	const uint32_t *c = (const uint32_t *)getsectiondata((const struct mach_header_64 *)mh, "__TEXT", "__stubs", &n);
	unsigned done = 0, failed = 0;
	for (unsigned long i = 0; c != NULL && i + 2 < n / 4; i++) {
		if ((c[i] & 0x9f00001f) != 0x90000010 || (c[i + 1] & 0xffc003ff) != 0xf9400210 || c[i + 2] != 0xd61f0200) {
			continue;
		}
		const int64_t pages = (int64_t)((uint64_t)((c[i] >> 5 & 0x7ffff) << 2 | (c[i] >> 29 & 3)) << 43) >> 31;
		uint64_t *slot = (uint64_t *)(((uintptr_t)(c + i) & ~0xfffull) + pages + (c[i + 1] >> 10 & 0xfff) * 8);
		void *to = *slot == (uintptr_t)real_sub ? (void *)rotate_sub : *slot == (uintptr_t)real_all ? (void *)rotate_all : NULL;
		if (to != NULL) {
			*(point(slot, to) ? &done : &failed) += 1;
		}
	}
	fprintf(stderr, "sweet-camfix: %u of CMCapture's pointers changed, %u not\n", done, failed);
}

static void (*real_prepare)(id, SEL), (*parent_prepare)(id, SEL);
static Ivar filter;

static void
prepare(id self, SEL s)
{
	if (object_getIvar(self, filter) == NULL) {
		static bool told;
		if (!told) {
			fprintf(stderr, "sweet-camfix: no pictures of the filters: no Metal here\n");
			told = true;
		}
		parent_prepare(self, s);
		return;
	}
	real_prepare(self, s);
}

static void (*mic_prepare)(id, SEL);
static ptrdiff_t no_filling;

static void
microphone(id self, SEL s)
{
	((uint8_t *)(void *)self)[no_filling] = 1;
	mic_prepare(self, s);
}

#define ASK(o, name) ((o) != NULL ? ((id (*)(id, SEL))objc_msgSend)((o), sel_registerName(name)) : NULL)

/*
 * A photo's noise reduction (BWGNRNode, GNR.videoprocessor) is a Metal program: without a device it takes the picture and never
 * gives one back. The picture goes on as it came.
 */
static void
unfiltered(id self, SEL s, CMSampleBufferRef b, id input)
{
	(void)s; (void)input;
	const id out = ASK(self, "output");
	if (out != NULL && b != NULL) {
		((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), b);
	}
}

/* with "1" in /private/var/sweet-camfix-trace on the card: a photo's way through CMCapture's nodes, errors and dropped pictures */
static void (*emit_sample)(id, SEL, CMSampleBufferRef), (*emit_error)(id, SEL, id), (*emit_dropped)(id, SEL, id);

static void
step(id out, const char *what, CMSampleBufferRef b)
{
	const id to = ASK(ASK(ASK(out, "consumer"), "input"), "node"), from = ASK(out, "node");
	const CVImageBufferRef i = b != NULL ? CMSampleBufferGetImageBuffer(b) : NULL;
	fprintf(stderr, "sweet-camfix: %s %s -> %s, %zux%zu\n", what, from != NULL ? object_getClassName(from) : "?",
	    to != NULL ? object_getClassName(to) : "nobody", i != NULL ? CVPixelBufferGetWidth(i) : 0, i != NULL ? CVPixelBufferGetHeight(i) : 0);
}

static void
traced_sample(id self, SEL s, CMSampleBufferRef b)
{
	if (b != NULL && CMGetAttachment(b, CFSTR("BWStillImageCaptureSettings"), NULL) != NULL) {
		step(self, "photo", b);
	}
	emit_sample(self, s, b);
}

static void
traced_error(id self, SEL s, id e)
{
	step(self, "ERROR", NULL);
	CFShow((CFTypeRef)e);
	emit_error(self, s, e);
}

static void
traced_dropped(id self, SEL s, id d)
{
	static uint32_t n;
	if (n++ < 40 || n % 100 == 0) {
		step(self, "dropped", NULL);
	}
	emit_dropped(self, s, d);
}

static void
trace(void)
{
	const Class c = objc_getClass("BWNodeOutput");
	char on = 0;
	const int f = open("/private/var/sweet-camfix-trace", O_RDONLY);
	if (f >= 0) {
		(void)read(f, &on, 1);
		close(f);
	}
	if (c == NULL || on != '1') {
		return;
	}
	const struct { const char *name; IMP new; void *old; } t[] = {
		{ "emitSampleBuffer:", (IMP)traced_sample, &emit_sample }, { "emitNodeError:", (IMP)traced_error, &emit_error },
		{ "emitDroppedSample:", (IMP)traced_dropped, &emit_dropped },
	};
	for (uint32_t i = 0; i < 3; i++) {
		const Method m = class_getInstanceMethod(c, sel_registerName(t[i].name));
		if (m != NULL) {
			*(IMP *)t[i].old = method_getImplementation(m);
			method_setImplementation(m, t[i].new);
		}
	}
	fprintf(stderr, "sweet-camfix: photos are traced\n");
}

/* the classes are there when CMCapture is; asked again until then */
static void
filters(void *times)
{
	const SEL s = sel_registerName("prepareForCurrentConfigurationToBecomeLive");
	const Class mic = objc_getClass("BWAudioSourceNode");
	const Class c = objc_getClass("BWMultiFilterThumbnailNode");
	if (c == NULL) {
		if ((uintptr_t)times < 60) {
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_global_queue(0, 0),
			    (void *)((uintptr_t)times + 1), filters);
		}
		return;
	}
	trace();
	const Class gnr = objc_getClass("BWGNRNode");
	const Method reduce = gnr != NULL ? class_getInstanceMethod(gnr, sel_registerName("renderSampleBuffer:forInput:")) : NULL;
	if (reduce != NULL) {
		class_replaceMethod(gnr, sel_registerName("renderSampleBuffer:forInput:"), (IMP)unfiltered, method_getTypeEncoding(reduce));
	}
	const Ivar gap = mic != NULL ? class_getInstanceVariable(mic, "_silenceFramesFillingDisabled") : NULL;
	if (gap != NULL) {
		no_filling = ivar_getOffset(gap);
		mic_prepare = (void (*)(id, SEL))class_getMethodImplementation(mic, s);
		class_replaceMethod(mic, s, (IMP)microphone, "v16@0:8");
	}
	fprintf(stderr, "sweet-camfix: the microphone's node: %s\n", gap != NULL ? "no silence for gaps" : "not as expected");
	const Method m = class_getInstanceMethod(c, s);
	filter = class_getInstanceVariable(c, "_filter");
	parent_prepare = (void (*)(id, SEL))class_getMethodImplementation(class_getSuperclass(c), s);
	if (m != NULL && filter != NULL && parent_prepare != NULL) {
		real_prepare = (void (*)(id, SEL))method_getImplementation(m);
		method_setImplementation(m, (IMP)prepare);
	}
	fprintf(stderr, "sweet-camfix: the filters' node: %s\n", real_prepare != NULL ? "guarded" : "not as expected");
}

__attribute__((constructor)) static void
sweet_camfix(void)
{
	filters(NULL);
	real_sub = VTPixelRotationSessionRotateSubImage;
	real_all = VTPixelRotationSessionRotateImage;
	_dyld_register_func_for_add_image(loaded);
}
