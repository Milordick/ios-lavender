/*
 * catest: CoreAnimation's own Metal renderer on SweetMetal (go file "ca").
 * CARenderer draws a CALayer tree into a texture of ours with the renderer
 * the window server uses (CA::OGL::MetalContext), in this process only. The
 * same tree is drawn by the CPU (-renderInContext: into a bitmap) and the
 * two are compared; both pictures go to /private/var/sweet-ca.raw (per case
 * W x W BGRA from the GPU, then W x W from the CPU; tools/ca-raw.py).
 */
#include "sgpu.h"

typedef struct objc_object *id;
typedef struct objc_selector *SEL;
typedef struct { double x, y, w, h; } Rect;
typedef struct { double x, y; } Point;
typedef struct { double a, b, c, d, tx, ty; } Affine;
typedef struct { uint64_t x, y, z, w, h, d; } Region;
extern id objc_msgSend(void);
extern id objc_getClass(const char *);
extern const char *object_getClassName(id);
extern SEL sel_registerName(const char *);
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern int snprintf(char *, size_t, const char *, ...);
extern int open(const char *, int, ...);
extern long write(int, const void *, unsigned long);
extern int close(int), access(const char *, int);
extern char *strstr(const char *, const char *);
extern int usleep(unsigned int);
#define M(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(n) sel_registerName(n)
#define W 128

static uint32_t gpu[W * W], cpu[W * W], img[32 * 32];
static void *cg;
static void *rgb;       /* CGColorSpace */

static void *
color(double r, double g, double b, double a)
{
	const double c[4] = { r, g, b, a };
	void *(*make)(void *, const double *) = dlsym(cg, "CGColorCreate");
	return make(rgb, c);
}

static id
layer(const char *cls, Rect f, void *bg)
{
	id l = M(id)(M(id)(objc_getClass(cls), S("alloc")), S("init"));
	M(void, Rect)(l, S("setFrame:"), f);
	if (bg) {
		M(void, void *)(l, S("setBackgroundColor:"), bg);
	}
	return l;
}

static void add(id a, id b) { M(void, id)(a, S("addSublayer:"), b); }

static const char *const names[] = { "solid + opacity", "image", "corner radius + border", "group opacity", "gradient", "rotation", "shadow", "mask",
	"image, flipped geometry" };
#define CASES (sizeof(names) / sizeof(names[0]))

static id
tree(unsigned k)
{
	Rect all = { 0, 0, W, W };
	id root = layer("CALayer", all, color(0, 0, 1, 1)), l, m;
	switch (k) {
	case 0:
		add(root, layer("CALayer", (Rect){ 0, 0, 32, 24 }, color(1, 0, 0, 1)));
		l = layer("CALayer", (Rect){ 50, 30, 40, 60 }, color(0, 1, 0, 1));
		M(void, float)(l, S("setOpacity:"), 0.5f);
		add(root, l);
		break;
	case 8:
		M(void, int)(root, S("setGeometryFlipped:"), 1);         /* fall through */
	case 1: {
		for (int i = 0; i < 32 * 32; i++) {
			img[i] = 0xff000000u | (uint32_t)(i % 32 * 8) << 16 | (uint32_t)(i / 32 * 8) << 8 | ((i / 4 ^ i / 128) & 1 ? 0xff : 0);
		}
		void *(*bc)(void *, size_t, size_t, size_t, size_t, void *, uint32_t) = dlsym(cg, "CGBitmapContextCreate");
		void *(*bi)(void *) = dlsym(cg, "CGBitmapContextCreateImage");
		l = layer("CALayer", (Rect){ 16, 8, 64, 96 }, 0);
		M(void, void *)(l, S("setContents:"), bi(bc(img, 32, 32, 8, 128, rgb, 0x2002)));
		add(root, l);
		break;
	}
	case 2:
		l = layer("CALayer", (Rect){ 16, 24, 96, 72 }, color(1, 1, 0, 1));
		M(void, double)(l, S("setCornerRadius:"), 20);
		M(void, double)(l, S("setBorderWidth:"), 5);
		M(void, void *)(l, S("setBorderColor:"), color(1, 0, 0, 1));
		add(root, l);
		break;
	case 3:
		l = layer("CALayer", (Rect){ 16, 16, 80, 80 }, color(1, 0, 0, 1));
		add(l, layer("CALayer", (Rect){ 30, 30, 70, 30 }, color(1, 1, 1, 1)));
		M(void, float)(l, S("setOpacity:"), 0.5f);
		M(void, int)(l, S("setAllowsGroupOpacity:"), 1);
		add(root, l);
		break;
	case 4: {
		const void *c[2] = { color(1, 0, 0, 1), color(0, 1, 0, 1) };
		id a = M(id, const void **, uint64_t)(objc_getClass("NSArray"), S("arrayWithObjects:count:"), c, 2);
		l = layer("CAGradientLayer", (Rect){ 10, 10, 100, 100 }, 0);
		M(void, id)(l, S("setColors:"), a);
		add(root, l);
		break;
	}
	case 5: {
		const double q = 0.8660254;
		l = layer("CALayer", (Rect){ 34, 34, 60, 60 }, color(1, 1, 1, 1));
		M(void, Affine)(l, S("setAffineTransform:"), (Affine){ q, 0.5, -0.5, q, 0, 0 });
		add(root, l);
		break;
	}
	case 6:
		l = layer("CALayer", (Rect){ 34, 34, 60, 60 }, color(1, 1, 1, 1));
		M(void, float)(l, S("setShadowOpacity:"), 1.0f);
		M(void, double)(l, S("setShadowRadius:"), 6);
		add(root, l);
		break;
	default:
		l = layer("CALayer", (Rect){ 14, 14, 100, 100 }, color(1, 1, 1, 1));
		m = layer("CALayer", (Rect){ 20, 20, 40, 40 }, color(0, 0, 0, 1));
		M(void, double)(m, S("setCornerRadius:"), 20);
		M(void, id)(l, S("setMask:"), m);
		add(root, l);
	}
	return root;
}

/* the worst channel difference, and how many pixels differ by more than 8, against the CPU's picture (flip: upside down) */
static uint32_t
compare(int flip, uint32_t *worst)
{
	uint32_t n = 0;
	*worst = 0;
	for (int y = 0; y < W; y++) {
		for (int x = 0; x < W; x++) {
			uint32_t a = gpu[y * W + x], b = cpu[(flip ? W - 1 - y : y) * W + x], d = 0;
			for (int c = 0; c < 32; c += 8) {
				int e = (int)(a >> c & 255) - (int)(b >> c & 255);
				e = e < 0 ? -e : e;
				d = (uint32_t)e > d ? (uint32_t)e : d;
			}
			*worst = d > *worst ? d : *worst;
			n += d > 8;
		}
	}
	return n;
}

/*
 * Which of these frameworks have all their extensions known to LaunchServices, at the place where they are: a bit each.
 * Since the database was made anew (go file "lsR") it keeps them over a restart; registering again took minutes.
 */
static unsigned
ls_known_posters(struct sg_device *d, const char *const *fw, unsigned count)
{
	void *(*od)(const char *) = (void *(*)(const char *))dlsym((void *)-2, "opendir");
	uint8_t *(*rd)(void *) = (uint8_t *(*)(void *))dlsym((void *)-2, "readdir");
	int (*cd)(void *) = (int (*)(void *))dlsym((void *)-2, "closedir");
	static const char *const sub[] = { "PlugIns", "Extensions" };
	unsigned have = 0;
	for (unsigned k = 0; od && rd && cd && k < count; k++) {
		unsigned all = 0, known = 0;
		char dir[160], path[300], t[200];
		for (int s = 0; s < 2; s++) {
			snprintf(dir, sizeof(dir), "/System/Library/PrivateFrameworks/%s.framework/%s", fw[k], sub[s]);
			void *f = od(dir);
			for (uint8_t *e; f && (e = rd(f)) != 0;) {
				const char *name = (const char *)e + 21;                /* struct dirent: d_name */
				if (!strstr(name, ".appex")) {
					continue;
				}
				all++;
				snprintf(path, sizeof(path), "%s/%s", dir, name);
				id at = M(id, const char *)(objc_getClass("NSString"), S("stringWithUTF8String:"), path);
				id b = M(id, id)(objc_getClass("NSBundle"), S("bundleWithPath:"), at);
				id ident = b ? M(id)(b, S("bundleIdentifier")) : 0;
				id p = ident ? M(id, id)(objc_getClass("LSPlugInKitProxy"), S("pluginKitProxyForIdentifier:"), ident) : 0;
				id u = p ? M(id)(p, S("bundleURL")) : 0;
				id where = u ? M(id)(u, S("path")) : 0;
				known += where && strstr(M(const char *)(where, S("UTF8String")), name) != 0;
			}
			if (f) {
				cd(f);
			}
		}
		have |= (unsigned)(all != 0 && known == all) << k;
		snprintf(t, sizeof(t), "ls: %s: %u of %u extensions known", fw[k], known, all);
		sg_log(d, t);
	}
	return have;
}

static volatile int ls_done, ls_ok;
/*
 * Go file "ls": LaunchServices registers the wallpaper extensions of the
 * system frameworks. The database was built before the kernel answered the
 * AMFI question (0227), when the extension point cache could not be read, so
 * every extension inside a framework was skipped and PosterBoard found no
 * provider of the default wallpaper. Needs the entitlement
 * com.apple.lsapplicationworkspace.rebuildappdatabases (sign-ent.py).
 */
void
ls_register_posters(struct sg_device *d, int how)
{
	static const char *const fw[] = { "WallpaperKit", "GradientPoster", "EmojiPoster", "PhotosUIPrivate", "UnityPoster",
		"PridePoster", "WatchFacesWallpaperSupport" };
	char t[300], path[120];
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", 2);
	id ws = M(id)(objc_getClass("LSApplicationWorkspace"), S("defaultWorkspace"));
	const unsigned have = how == 2 ? 0 : ls_known_posters(d, fw, sizeof(fw) / sizeof(fw[0]));
	snprintf(t, sizeof(t), "ls: known already: %#x of %#x", have, (1u << sizeof(fw) / sizeof(fw[0])) - 1);
	sg_log(d, t);
	for (unsigned i = 0; i < sizeof(fw) / sizeof(fw[0]); i++) {
		if (how == 0 || (have >> i & 1)) {
			continue;
		}
		snprintf(path, sizeof(path), "/System/Library/PrivateFrameworks/%s.framework", fw[i]);
		id s = M(id, const char *)(objc_getClass("NSString"), S("stringWithUTF8String:"), path);
		id u = M(id, id, int)(objc_getClass("NSURL"), S("fileURLWithPath:isDirectory:"), s, 1);
		static struct sg_device *log;
		log = d;
		ls_done = ls_ok = 0;
		M(void, id, void (^)(int, id))(ws, S("rebuildDatabaseContentForFrameworkAtURL:completionHandler:"), u, ^(int ok, id e) {
			if (!ok && e) {
				char m[300];
				snprintf(m, sizeof(m), "ls: %s", M(const char *)(M(id)(e, S("description")), S("UTF8String")));
				sg_log(log, m);
			}
			ls_ok = ok;
			ls_done = 1;
		});
		for (int k = 0; k < 300 && !ls_done; k++) {
			usleep(100000);
		}
		snprintf(t, sizeof(t), "ls: %s: %s", fw[i], !ls_done ? "no answer in 30 s" : ls_ok ? "registered" : "failed");
		sg_log(d, t);
	}
}

/* Go file "lsq": which extensions LaunchServices knows. */
void
ls_query(struct sg_device *d)
{
	static const char *const ids[] = { "com.apple.mobileslideshow.photospicker", "com.apple.mobileslideshow.photo-picker",
		"com.apple.mobileslideshow.PhotosReliveWidget", "com.apple.PhotosUIPrivate.PhotosPosterProvider",
		"com.apple.WallpaperKit.CollectionsPoster", "com.apple.UIKit.ColorPicker", "com.apple.CloudDocsUI.DocumentPicker" };
	char t[300];
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", 2);
	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		id s = M(id, const char *)(objc_getClass("NSString"), S("stringWithUTF8String:"), ids[i]);
		id p = M(id, id)(objc_getClass("LSPlugInKitProxy"), S("pluginKitProxyForIdentifier:"), s);
		id u = p ? M(id)(p, S("bundleURL")) : 0;
		id w = u ? M(id)(u, S("path")) : 0;
		snprintf(t, sizeof(t), "lsq: %s: %s %s", ids[i], p ? "known" : "NOT known", w ? M(const char *)(w, S("UTF8String")) : "");
		sg_log(d, t);
	}
}

/*
 * Go file "lsr": registers what /private/var/sweet-ls.txt names, one a line:
 * "u PATH" forgets an extension, "f PATH" a framework with its extensions.
 */
extern long read(int, void *, unsigned long);
void
ls_register_list(struct sg_device *d)
{
	static char b[8192];
	static struct sg_device *log;
	char t[400];
	int f = open("/private/var/sweet-ls.txt", 0);
	long n = f < 0 ? 0 : read(f, b, sizeof(b) - 1);
	log = d;
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", 2);
	id ws = M(id)(objc_getClass("LSApplicationWorkspace"), S("defaultWorkspace"));
	for (long i = 0; i < n;) {
		char *l = b + i;
		while (i < n && b[i] != '\n' && b[i] != '\r') {
			i++;
		}
		b[i++] = 0;
		if ((l[0] != 'f' && l[0] != 'u') || l[1] != ' ') {
			continue;
		}
		id s = M(id, const char *)(objc_getClass("NSString"), S("stringWithUTF8String:"), l + 2);
		id u = M(id, id, int)(objc_getClass("NSURL"), S("fileURLWithPath:isDirectory:"), s, 1);
		ls_done = ls_ok = 0;
		if (l[0] == 'u') {
			ls_ok = M(signed char, id)(ws, S("unregisterPlugin:"), u);
			snprintf(t, sizeof(t), "lsr: forget: %d: %s", ls_ok, l + 2);
			sg_log(d, t);
			continue;
		}
		{
			M(void, id, void (^)(int, id))(ws, S("rebuildDatabaseContentForFrameworkAtURL:completionHandler:"), u, ^(int ok, id e) {
				if (!ok && e) {
					char m[300];
					snprintf(m, sizeof(m), "lsr: %s", M(const char *)(M(id)(e, S("description")), S("UTF8String")));
					sg_log(log, m);
				}
				ls_ok = ok;
				ls_done = 1;
			});
			for (int k = 0; k < 100 && !ls_done; k++) {
				usleep(100000);
			}
		}
		snprintf(t, sizeof(t), "lsr: %s: %s", !ls_done ? "no answer" : ls_ok ? "registered" : "FAILED", l + 2);
		sg_log(d, t);
	}
}

static unsigned long
ls_count(id ws, const char *what)
{
	id a = M(id)(ws, S(what));
	return a ? M(unsigned long)(a, S("count")) : 0;
}

/*
 * Go file "lsR": LaunchServices reads all system apps again, with their
 * extensions. The list on the card is from before kernel 0227, when the
 * extension point cache (/System/Library/xpc/extensions.plist) could not be
 * checked and every extension of an app was left out.
 */
void
ls_rebuild(struct sg_device *d)
{
	char t[200];
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", 2);
	id ws = M(id)(objc_getClass("LSApplicationWorkspace"), S("defaultWorkspace"));
	snprintf(t, sizeof(t), "lsR: before: %lu apps, %lu extensions", ls_count(ws, "allInstalledApplications"), ls_count(ws, "installedPlugins"));
	sg_log(d, t);
	int ok = M(signed char, int, int, int)(ws, S("_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:"), 1, 0, 0);
	snprintf(t, sizeof(t), "lsR: %s; now %lu apps, %lu extensions", ok ? "rebuilt" : "FAILED", ls_count(ws, "allInstalledApplications"),
	    ls_count(ws, "installedPlugins"));
	sg_log(d, t);
}

/*
 * Go files "apl": the apps the home screen may show, a line each; "app ID":
 * open that app (as tapping it does), so that all of them can be tried from
 * the PC.
 */
void
app_list(struct sg_device *d)
{
	char t[300];
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", 2);
	id a = M(id)(M(id)(objc_getClass("LSApplicationWorkspace"), S("defaultWorkspace")), S("allInstalledApplications"));
	unsigned long n = a ? M(unsigned long)(a, S("count")) : 0;
	id hidden = M(id, const char *)(objc_getClass("NSString"), S("stringWithUTF8String:"), "hidden");
	for (unsigned long i = 0; i < n; i++) {
		id p = M(id, unsigned long)(a, S("objectAtIndex:"), i), tags = M(id)(p, S("appTags"));
		id b = M(id)(p, S("applicationIdentifier")), nm = M(id)(p, S("localizedName"));
		if (!b || (tags && M(signed char, id)(tags, S("containsObject:"), hidden))) {
			continue;
		}
		snprintf(t, sizeof(t), "apl: %s | %s", M(const char *)(b, S("UTF8String")), nm ? M(const char *)(nm, S("UTF8String")) : "");
		sg_log(d, t);
	}
}

/* "mg KEY ...": does MobileGestalt answer these? The kind of the answer only: several of them name the phone. */
void
gestalt_ask(struct sg_device *d, const char *keys)
{
	char b[80], t[200];
	id (*ask)(id, void *, int *) = (id (*)(id, void *, int *))dlsym(dlopen("/usr/lib/libMobileGestalt.dylib", 2), "MGCopyAnswerWithError");
	while (ask && *keys) {
		int n = 0, err = 0;
		while (*keys && *keys <= ' ') {
			keys++;
		}
		for (; *keys > ' '; keys++) {
			if (n < 79) {
				b[n++] = *keys;
			}
		}
		b[n] = 0;
		if (!n) {
			break;
		}
		id v = ask(M(id, const char *)(objc_getClass("NSString"), S("stringWithUTF8String:"), b), 0, &err);
		snprintf(t, sizeof(t), "mg: %s: %s, error %d", b, v ? object_getClassName(v) : "NOTHING", err);
		sg_log(d, t);
	}
}

/* "xpc NAME": an empty message to a service, so that launchd starts its program; the kind of the answer */
void
xpc_wake(struct sg_device *d, const char *name)
{
	char b[80], t[200];
	int n = 0;
	void *x = dlopen("/usr/lib/system/libxpc.dylib", 2);
	void *(*open)(const char *, void *, unsigned long) = (void *(*)(const char *, void *, unsigned long))dlsym(x, "xpc_connection_create_mach_service");
	void (*handler)(void *, void (^)(void *)) = (void (*)(void *, void (^)(void *)))dlsym(x, "xpc_connection_set_event_handler");
	void (*resume)(void *) = (void (*)(void *))dlsym(x, "xpc_connection_resume");
	void *(*make)(const void *, const void *, unsigned long) = (void *(*)(const void *, const void *, unsigned long))dlsym(x, "xpc_dictionary_create");
	void (*post)(void *, void *) = (void (*)(void *, void *))dlsym(x, "xpc_connection_send_message");
	for (; name[n] > ' ' && n < 79; n++) {
		b[n] = name[n];
	}
	b[n] = 0;
	if (open && handler && resume && make && post) {
		void *c = open(b, 0, 0);
		handler(c, ^(void *event) { (void)event; });
		resume(c);
		post(c, make(0, 0, 0));
		for (int i = 0; i < 20; i++) {
			usleep(500000);
		}
	}
	snprintf(t, sizeof(t), "xpc: %s: sent", b);
	sg_log(d, t);
}

/* "disk": 1 MB in 16 writes into a file of our own, plain, uncached and flushed each time, where AFC writes and where we do */
void
disk_speed(struct sg_device *d)
{
	static const char *const dir[] = { "/private/var", "/private/var/mobile/Media/Downloads" };
	static const char *const how[] = { "plain", "uncached", "flushed each time" };
	static uint8_t piece[65536];
	uint64_t (*now)(int) = (uint64_t (*)(int))dlsym((void *)-2, "clock_gettime_nsec_np");
	int (*ctl)(int, int, ...) = (int (*)(int, int, ...))dlsym((void *)-2, "fcntl");
	int (*flush)(int) = (int (*)(int))dlsym((void *)-2, "fsync");
	int (*rm)(const char *) = (int (*)(const char *))dlsym((void *)-2, "unlink");
	char p[160], t[200];
	for (unsigned i = 0; i < sizeof(piece); i++) {
		piece[i] = (uint8_t)(i * 7 + (i >> 8));
	}
	for (int k = 0; now && ctl && flush && rm && k < 6; k++) {
		snprintf(p, sizeof(p), "%s/sweet-disk-speed-test", dir[k / 3]);
		int f = open(p, 0x601 /* write, create, empty */, 0644), bad = 0;
		if (f < 0) {
			snprintf(t, sizeof(t), "disk: %s: cannot make a file", dir[k / 3]);
			sg_log(d, t);
			continue;
		}
		if (k % 3 == 1) {
			(void)ctl(f, 48 /* F_NOCACHE */, 1);
		}
		uint64_t a = now(4 /* CLOCK_MONOTONIC_RAW */), most = 0;
		for (int i = 0; i < 16; i++) {
			uint64_t b = now(4);
			bad += write(f, piece, sizeof(piece)) != (long)sizeof(piece);
			if (k % 3 == 2) {
				bad += flush(f) != 0;
			}
			b = now(4) - b;
			most = b > most ? b : most;
		}
		uint64_t w = now(4) - a;
		a = now(4);
		bad += flush(f) != 0;
		uint64_t s = now(4) - a;
		close(f);
		bad += rm(p) != 0;
		snprintf(t, sizeof(t), "disk: %s, %s: 1 MB in %u ms (longest 64 KB %u ms), then flush %u ms, errors %d", dir[k / 3], how[k % 3],
		    (unsigned)(w / 1000000), (unsigned)(most / 1000000), (unsigned)(s / 1000000), bad);
		sg_log(d, t);
	}
}

void
app_open(struct sg_device *d, const char *name)
{
	char b[160], t[260];
	int n = 0, url = 0;
	while (*name == ' ') {
		name++;
	}
	for (; name[n] > ' ' && n < 159; n++) {
		url |= name[n] == ':';                  /* "maps://?saddr=A&daddr=B": a URL, not an app's name */
		b[n] = name[n];
	}
	b[n] = 0;
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", 2);
	id s = M(id, const char *)(objc_getClass("NSString"), S("stringWithUTF8String:"), b);
	id ws = M(id)(objc_getClass("LSApplicationWorkspace"), S("defaultWorkspace"));
	int ok = url ? M(signed char, id, id)(ws, S("openSensitiveURL:withOptions:"), M(id, id)(objc_getClass("NSURL"), S("URLWithString:"), s), (id)0) :
	    M(signed char, id)(ws, S("openApplicationWithBundleID:"), s);
	snprintf(t, sizeof(t), "app: %s: %s", b, ok ? "opened" : "NOT opened");
	sg_log(d, t);
}

void
ca_test(struct sg_device *d, id dev)
{
	char t[200];
	void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", 2);
	cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", 2);
	void *(*space)(void) = cg ? dlsym(cg, "CGColorSpaceCreateDeviceRGB") : 0;
	double (*now)(void) = qc ? dlsym(qc, "CACurrentMediaTime") : 0;
	id *kq = qc ? dlsym(qc, "kCARendererMetalCommandQueue") : 0;
	if (!space || !now || !kq) {
		sg_log(d, "catest: QuartzCore or CoreGraphics not loaded");
		return;
	}
	rgb = space();
	id q = M(id)(dev, S("newCommandQueue"));
	id opt = M(id, id, id)(objc_getClass("NSDictionary"), S("dictionaryWithObject:forKey:"), q, *kq);
	id tx = objc_getClass("CATransaction");
	int fd = open("/private/var/sweet-ca.raw", 0x601, 0644);
	for (unsigned k = 0; k < CASES; k++) {
		snprintf(t, sizeof(t), "catest: %u %s", k, names[k]);
		sg_log(d, t);
		id td = M(id, uint64_t, uint64_t, uint64_t, int)(objc_getClass("MTLTextureDescriptor"),
		    S("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), 80, W, W, 0);
		M(void, uint64_t)(td, S("setUsage:"), 5);
		id tex = M(id, id)(dev, S("newTextureWithDescriptor:"), td);
		M(void)(tx, S("begin"));
		M(void, int)(tx, S("setDisableActions:"), 1);
		id root = tree(k);
		id r = M(id, id, id)(objc_getClass("CARenderer"), S("rendererWithMTLTexture:options:"), tex, opt);
		if (!r) {
			sg_log(d, "catest: no CARenderer");
			break;
		}
		M(void, id)(r, S("setLayer:"), root);
		M(void, Rect)(r, S("setBounds:"), (Rect){ 0, 0, W, W });
		M(void)(tx, S("commit"));
		M(void)(tx, S("flush"));
		uint64_t t0 = sg_now_ns();
		M(void, double, void *)(r, S("beginFrameAtTime:timeStamp:"), now(), 0);
		M(void, Rect)(r, S("addUpdateRect:"), (Rect){ 0, 0, W, W });
		M(void)(r, S("render"));
		M(void)(r, S("endFrame"));
		id cb = M(id)(q, S("commandBuffer"));           /* after the renderer's on the one ring */
		M(void)(cb, S("commit"));
		M(void)(cb, S("waitUntilCompleted"));
		uint64_t t1 = sg_now_ns();
		M(void, void *, uint64_t, Region, uint64_t)(tex, S("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), gpu, W * 4,
		    (Region){ 0, 0, 0, W, W, 1 }, 0);
		void *(*bc)(void *, size_t, size_t, size_t, size_t, void *, uint32_t) = dlsym(cg, "CGBitmapContextCreate");
		void (*rel)(void *) = dlsym(cg, "CGContextRelease");
		for (int i = 0; i < W * W; i++) {
			cpu[i] = 0;
		}
		void *c = bc(cpu, W, W, 8, W * 4, rgb, 0x2002);         /* premultiplied first, 32-bit little endian: BGRA */
		M(void, void *)(root, S("renderInContext:"), c);
		rel(c);
		uint32_t w0, w1, n0 = compare(0, &w0), n1 = compare(1, &w1);
		snprintf(t, sizeof(t), "catest: %u %s: %u of %u pixels differ (worst %u)%s, %llu us; corner %08x middle %08x", k, names[k],
		    n0 < n1 ? n0 : n1, W * W, n0 < n1 ? w0 : w1, n0 < n1 ? "" : " upside down", (unsigned long long)(t1 - t0) / 1000,
		    gpu[0], gpu[W * W / 2 + W / 2]);
		sg_log(d, t);
		if (fd >= 0) {
			(void)write(fd, gpu, sizeof(gpu));
			(void)write(fd, cpu, sizeof(cpu));
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	sg_log(d, "catest: done");
}
