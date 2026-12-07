// Low-resource native macOS companion binary for Desk Media Controller.
// Compile with companion/macos/build.sh (Apple clang + ARC + system frameworks).

#import <AudioToolbox/AudioToolbox.h>
#import <CommonCrypto/CommonDigest.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <ImageIO/ImageIO.h>

#include <arpa/inet.h>
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_BLE_NAME "Desk Media Ctrl"
#define ART_W 84
#define ART_H 84
#define ART_RGB565_LEN (ART_W * ART_H * 2)
#define MAX_WS_FRAME (1024 * 1024)
#define MAX_DURATION_S 86399.0
#define DISCOVERY_PORT 42100
#define DISCOVERY_REQ "DMC_DISCOVER_V1"

static NSString *const kWsGuid = @"258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

enum {
    WS_OP_TEXT = 0x1,
    WS_OP_BIN = 0x2,
    WS_OP_CLOSE = 0x8,
    WS_OP_PING = 0x9,
    WS_OP_PONG = 0xA,
};

// ---- Global Signal & BLE Event Pipes -----------------------------------------------------
static volatile sig_atomic_t g_stop = 0;
static int g_sig_pipe[2] = {-1, -1};
static int g_ble_pipe[2] = {-1, -1};
static pid_t g_mc_pid = -1;

// Keep IOKit notification port + iterators alive for the process lifetime.
static IONotificationPortRef g_ble_notify_port = NULL;
static io_iterator_t g_ble_pub_iter = 0;
static io_iterator_t g_ble_term_iter = 0;

static void set_nonblock_cloexec(int fd) {
    if (fd < 0) return;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    int fdflags = fcntl(fd, F_GETFD, 0);
    if (fdflags >= 0) {
        (void)fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
    }
}

static void drain_pipe(int fd) {
    if (fd < 0) return;
    uint8_t buf[64];
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
}

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
    if (g_sig_pipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t r = write(g_sig_pipe[1], &b, 1);
        (void)r;
    }
}

static void init_ipc_pipes(void) {
    if (pipe(g_sig_pipe) == 0) {
        set_nonblock_cloexec(g_sig_pipe[0]);
        set_nonblock_cloexec(g_sig_pipe[1]);
    }
    if (pipe(g_ble_pipe) == 0) {
        set_nonblock_cloexec(g_ble_pipe[0]);
        set_nonblock_cloexec(g_ble_pipe[1]);
    }
}

// ---- Timing Helpers ----------------------------------------------------------------------
static double mono_now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double utc_now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

// ---- CLI Options -------------------------------------------------------------------------
@interface AppConfig : NSObject
@property (nonatomic, assign, nullable) const char *host;
@property (nonatomic, assign) int port;
@property (nonatomic, assign) double interval;
@property (nonatomic, assign) double idle_poll;
@property (nonatomic, copy) NSString *ble_name;
@property (nonatomic, assign) bool no_ble_gate;
@property (nonatomic, assign) bool check_ble;
@property (nonatomic, assign) bool quiet;
@property (nonatomic, assign) bool debug;
@end

@implementation AppConfig
@end

static const char *kUsage =
    "Usage: desk_media_sync [host] [--port 80] [--interval 1.0] [--idle-poll 8.0]\n"
    "                       [--ble-name 'Desk Media Ctrl'] [--no-ble-gate]\n"
    "                       [--check-ble] [--quiet] [--debug]\n";

static AppConfig *parse_args(int argc, char *const argv[]) {
    AppConfig *cfg = [[AppConfig alloc] init];
    cfg.host = NULL;
    cfg.port = 80;
    cfg.interval = 1.0;
    cfg.idle_poll = 8.0;
    cfg.ble_name = @DEFAULT_BLE_NAME;
    cfg.no_ble_gate = false;
    cfg.check_ble = false;
    cfg.quiet = false;
    cfg.debug = false;

    for (int i = 1; i < argc; i++) {
        const char *tok = argv[i];
        if (strcmp(tok, "-h") == 0 || strcmp(tok, "--help") == 0) {
            fputs(kUsage, stdout);
            exit(0);
        } else if (strcmp(tok, "--no-ble-gate") == 0) {
            cfg.no_ble_gate = true;
        } else if (strcmp(tok, "--check-ble") == 0) {
            cfg.check_ble = true;
        } else if (strcmp(tok, "--quiet") == 0) {
            cfg.quiet = true;
        } else if (strcmp(tok, "--debug") == 0) {
            cfg.debug = true;
        } else if (strcmp(tok, "--port") == 0 || strcmp(tok, "--interval") == 0 ||
                   strcmp(tok, "--idle-poll") == 0 || strcmp(tok, "--ble-name") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: %s requires a value\n%s", tok, kUsage);
                exit(2);
            }
            const char *val = argv[++i];
            char *endp = NULL;
            if (strcmp(tok, "--port") == 0) {
                long v = strtol(val, &endp, 10);
                if (!val[0] || (endp && *endp) || v <= 0 || v > 65535) {
                    fprintf(stderr, "error: invalid value for --port: %s\n", val);
                    exit(2);
                }
                cfg.port = (int)v;
            } else if (strcmp(tok, "--interval") == 0) {
                double v = strtod(val, &endp);
                if (!val[0] || (endp && *endp) || v <= 0.0) {
                    fprintf(stderr, "error: invalid value for --interval: %s\n", val);
                    exit(2);
                }
                cfg.interval = v;
            } else if (strcmp(tok, "--idle-poll") == 0) {
                double v = strtod(val, &endp);
                if (!val[0] || (endp && *endp) || v <= 0.0) {
                    fprintf(stderr, "error: invalid value for --idle-poll: %s\n", val);
                    exit(2);
                }
                cfg.idle_poll = v;
            } else if (strcmp(tok, "--ble-name") == 0) {
                cfg.ble_name = [NSString stringWithUTF8String:val] ?: @DEFAULT_BLE_NAME;
            }
        } else if (tok[0] == '-') {
            fprintf(stderr, "error: unknown option %s\n%s", tok, kUsage);
            exit(2);
        } else if (cfg.host == NULL) {
            cfg.host = tok;
        } else {
            fprintf(stderr, "error: unexpected argument %s\n%s", tok, kUsage);
            exit(2);
        }
    }
    return cfg;
}

// ---- In-Process IOKit BLE Gate + Push Notifications -------------------------------------
static void drain_iokit_iterator(io_iterator_t iter) {
    if (!iter) return;
    io_object_t svc;
    while ((svc = IOIteratorNext(iter)) != 0) {
        IOObjectRelease(svc);
    }
}

static void on_ble_hid_changed(void *refcon, io_iterator_t iterator) {
    (void)refcon;
    drain_iokit_iterator(iterator);
    if (g_ble_pipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t r = write(g_ble_pipe[1], &b, 1);
        (void)r;
    }
}

static void setup_ble_notifications(void) {
    if (g_ble_notify_port != NULL) return;
    CFMutableDictionaryRef matching = IOServiceMatching("IOHIDDevice");
    if (!matching) return;

    IONotificationPortRef port = IONotificationPortCreate(0);
    if (!port) {
        CFRelease(matching);
        return;
    }
    dispatch_queue_t q = dispatch_queue_create("com.deskmediactrl.ble", DISPATCH_QUEUE_SERIAL);
    IONotificationPortSetDispatchQueue(port, q);

    // IOServiceAddMatchingNotification consumes 1 reference per call; retain once for 2 calls.
    CFRetain(matching);
    kern_return_t kr1 = IOServiceAddMatchingNotification(
        port, kIOPublishNotification, matching, on_ble_hid_changed, NULL, &g_ble_pub_iter);
    if (kr1 == KERN_SUCCESS) {
        drain_iokit_iterator(g_ble_pub_iter);
    }
    kern_return_t kr2 = IOServiceAddMatchingNotification(
        port, kIOTerminatedNotification, matching, on_ble_hid_changed, NULL, &g_ble_term_iter);
    if (kr2 == KERN_SUCCESS) {
        drain_iokit_iterator(g_ble_term_iter);
    }
    g_ble_notify_port = port;
}

static NSArray<NSString *> *list_ble_products(void) {
    NSMutableArray<NSString *> *out = [NSMutableArray array];
    CFMutableDictionaryRef matching = IOServiceMatching("IOHIDDevice");
    if (!matching) return out;

    io_iterator_t iter = 0;
    // IOServiceGetMatchingServices consumes one reference to `matching`.
    kern_return_t kr = IOServiceGetMatchingServices(0, matching, &iter);
    if (kr != KERN_SUCCESS || !iter) {
        return out;
    }

    CFTypeID str_type = CFStringGetTypeID();
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        CFTypeRef val = IORegistryEntryCreateCFProperty(svc, CFSTR("Product"), kCFAllocatorDefault, 0);
        if (val) {
            if (CFGetTypeID(val) == str_type) {
                NSString *s = [(__bridge NSString *)val
                    stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
                if (s.length > 0) {
                    [out addObject:s];
                }
            }
            CFRelease(val);
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);
    return out;
}

static bool is_ble_connected(NSString *target_name) {
    NSString *target = [target_name
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]].lowercaseString;
    if (target.length == 0) return true;
    for (NSString *prod in list_ble_products()) {
        if ([prod.lowercaseString containsString:target]) {
            return true;
        }
    }
    return false;
}

static int print_ble_diagnostics(NSString *target_name) {
    NSString *target = [target_name
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSString *low = target.lowercaseString;
    printf("Platform: darwin (native) | Looking for BLE device: '%s'\n", target.UTF8String ?: "");
    printf("macOS HID source: IOKit\n");
    bool matched = (low.length == 0);
    for (NSString *prod in list_ble_products()) {
        bool hit = (low.length > 0 && [prod.lowercaseString containsString:low]);
        if (hit) matched = true;
        printf("  - '%s'%s\n", prod.UTF8String ?: "", hit ? " <-- MATCH" : "");
    }
    printf("Result: %s\n", matched ? "CONNECTED" : "NOT CONNECTED");
    return matched ? 0 : 1;
}

// ---- In-Process CoreAudio Volume & Mute --------------------------------------------------
static UInt32 fourcc(const char s[5]) {
    return ((UInt32)(uint8_t)s[0] << 24) |
           ((UInt32)(uint8_t)s[1] << 16) |
           ((UInt32)(uint8_t)s[2] << 8)  |
           ((UInt32)(uint8_t)s[3]);
}

static void read_coreaudio_volume(int *out_vol, int *out_muted) {
    *out_vol = -1;
    *out_muted = -1;

    AudioDeviceID dev_id = 0;
    UInt32 sz = sizeof(dev_id);
    AudioObjectPropertyAddress dev_addr = { fourcc("dOut"), fourcc("glob"), 0 };
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &dev_addr, 0, NULL, &sz, &dev_id) != noErr || dev_id == 0) {
        return;
    }

    const UInt32 vol_sels[3] = { fourcc("vmvc"), fourcc("volm"), fourcc("volm") };
    const UInt32 vol_elems[3] = { 0, 0, 1 };
    for (int i = 0; i < 3; i++) {
        Float32 vol_f = 0.0f;
        UInt32 vsz = sizeof(vol_f);
        AudioObjectPropertyAddress vaddr = { vol_sels[i], fourcc("outp"), vol_elems[i] };
        if (AudioObjectGetPropertyData(dev_id, &vaddr, 0, NULL, &vsz, &vol_f) == noErr) {
            int pct = (int)lroundf(vol_f * 100.0f);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            *out_vol = pct;
            break;
        }
    }

    for (UInt32 elem = 0; elem <= 2; elem++) {
        UInt32 mute_u = 0;
        UInt32 msz = sizeof(mute_u);
        AudioObjectPropertyAddress maddr = { fourcc("mute"), fourcc("outp"), elem };
        if (AudioObjectGetPropertyData(dev_id, &maddr, 0, NULL, &msz, &mute_u) == noErr) {
            *out_muted = (mute_u != 0) ? 1 : 0;
            break;
        }
    }
}

static NSString *get_local_host_name(void) {
    NSString *hn = [[NSProcessInfo processInfo] hostName] ?: @"";
    if ([hn.lowercaseString hasSuffix:@".local"] && hn.length > 6) {
        hn = [hn substringToIndex:hn.length - 6];
    }
    hn = [hn stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (hn.length > 23) {
        hn = [hn substringToIndex:23];
    }
    return hn;
}

// ---- In-Process ImageIO + CoreGraphics Artwork -> 84x84 RGB565 ---------------------------
static NSData *convert_image_to_rgb565(NSData *raw) {
    if (!raw || raw.length == 0) return nil;

    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)raw, NULL);
    if (!src) return nil;

    CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
    CFRelease(src);
    if (!img) return nil;

    size_t w = CGImageGetWidth(img);
    size_t h = CGImageGetHeight(img);
    if (w == 0 || h == 0) {
        CGImageRelease(img);
        return nil;
    }

    CGImageRef cropped = NULL;
    if (w != h) {
        size_t side = (w < h) ? w : h;
        CGRect crop_rect = CGRectMake((CGFloat)((w - side) / 2), (CGFloat)((h - side) / 2), (CGFloat)side, (CGFloat)side);
        cropped = CGImageCreateWithImageInRect(img, crop_rect);
    }
    CGImageRef draw_img = cropped ? cropped : img;

    uint8_t rgba[ART_W * ART_H * 4];
    memset(rgba, 0, sizeof(rgba));

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    if (!cs) {
        if (cropped) CGImageRelease(cropped);
        CGImageRelease(img);
        return nil;
    }

    CGBitmapInfo bi = (CGBitmapInfo)kCGImageAlphaPremultipliedLast | (CGBitmapInfo)kCGBitmapByteOrder32Big;
    CGContextRef ctx = CGBitmapContextCreate(rgba, ART_W, ART_H, 8, ART_W * 4, cs, bi);
    CGColorSpaceRelease(cs);

    if (!ctx) {
        if (cropped) CGImageRelease(cropped);
        CGImageRelease(img);
        return nil;
    }

    // Fill with card background #1A2030 so transparent PNG artwork composites cleanly.
    CGContextSetRGBFillColor(ctx, 26.0 / 255.0, 32.0 / 255.0, 48.0 / 255.0, 1.0);
    CGContextFillRect(ctx, CGRectMake(0, 0, ART_W, ART_H));
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, ART_W, ART_H), draw_img);

    CGContextRelease(ctx);
    if (cropped) CGImageRelease(cropped);
    CGImageRelease(img);

    NSMutableData *out = [NSMutableData dataWithLength:ART_RGB565_LEN];
    uint8_t *dst = (uint8_t *)out.mutableBytes;
    size_t j = 0;
    for (size_t i = 0; i < (size_t)(ART_W * ART_H); i++) {
        uint16_t r = rgba[i * 4 + 0];
        uint16_t g = rgba[i * 4 + 1];
        uint16_t b = rgba[i * 4 + 2];
        uint16_t val = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        dst[j++] = (uint8_t)(val & 0xFF);
        dst[j++] = (uint8_t)((val >> 8) & 0xFF);
    }
    return out;
}

static NSData *sha1_digest(NSData *data) {
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    CC_SHA1(data.bytes, (CC_LONG)data.length, digest);
    return [NSData dataWithBytes:digest length:CC_SHA1_DIGEST_LENGTH];
}

// ---- Source Classifier & Safari Web App Resolver -----------------------------------------
static NSMutableDictionary<NSString *, NSString *> *g_webapp_cache = nil;

static NSString *resolve_macos_webapp_hint(NSString *bundle_id, int pid) {
    if (!bundle_id || bundle_id.length == 0) return @"";
    if (!g_webapp_cache) g_webapp_cache = [NSMutableDictionary dictionary];

    NSString *cached = g_webapp_cache[bundle_id];
    if (cached != nil) return cached;

    NSString *low_id = [bundle_id
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]].lowercaseString;
    if (![low_id hasPrefix:@"com.apple.safari.webapp."]) {
        return @"";
    }

    NSFileManager *fm = [NSFileManager defaultManager];
    NSMutableArray<NSString *> *roots = [NSMutableArray array];
    NSString *user_apps = [@"~/Applications" stringByExpandingTildeInPath];
    [roots addObject:user_apps];

    NSArray<NSString *> *sub_entries = [fm contentsOfDirectoryAtPath:user_apps error:nil];
    for (NSString *entry in sub_entries) {
        if (![entry.lowercaseString hasSuffix:@".app"]) {
            NSString *full = [user_apps stringByAppendingPathComponent:entry];
            BOOL is_dir = NO;
            if ([fm fileExistsAtPath:full isDirectory:&is_dir] && is_dir) {
                [roots addObject:full];
            }
        }
    }
    [roots addObject:@"/Applications"];

    NSMutableArray<NSString *> *parts = [NSMutableArray array];
    for (NSString *dir in roots) {
        NSArray<NSString *> *apps = [fm contentsOfDirectoryAtPath:dir error:nil];
        for (NSString *app in apps) {
            if (![app.lowercaseString hasSuffix:@".app"]) continue;
            NSString *plist_path = [[dir stringByAppendingPathComponent:app]
                stringByAppendingPathComponent:@"Contents/Info.plist"];
            NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plist_path];
            if (![info isKindOfClass:[NSDictionary class]]) continue;
            id cf_obj = info[@"CFBundleIdentifier"];
            if (![cf_obj isKindOfClass:[NSString class]]) continue;
            NSString *cf_id = [((NSString *)cf_obj)
                stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]].lowercaseString;
            if (![cf_id isEqualToString:low_id]) continue;

            [parts addObject:app];
            for (NSString *k in @[@"CFBundleDisplayName", @"CFBundleName"]) {
                if ([info[k] isKindOfClass:[NSString class]] && ((NSString *)info[k]).length > 0) {
                    [parts addObject:info[k]];
                }
            }
            id man_obj = info[@"Manifest"];
            if ([man_obj isKindOfClass:[NSDictionary class]]) {
                NSDictionary *man = (NSDictionary *)man_obj;
                for (NSString *k in @[@"start_url", @"name", @"short_name"]) {
                    if ([man[k] isKindOfClass:[NSString class]] && ((NSString *)man[k]).length > 0) {
                        [parts addObject:man[k]];
                    }
                }
            }
            break;
        }
        if (parts.count > 0) break;
    }

    (void)pid;
    NSString *resolved = [parts componentsJoinedByString:@" "];
    g_webapp_cache[bundle_id] = resolved;
    return resolved;
}

static NSString *classify_source(NSString *app_id, NSString *title) {
    NSString *low = [(app_id ?: @"")
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]].lowercaseString;
    if ([low containsString:@"spotify"]) return @"spotify";

    NSString *title_low = (title ?: @"").lowercaseString;
    if ([low containsString:@"youtube"] || [low containsString:@"ytmusic"] ||
        [low containsString:@"music.youtube"] || [title_low containsString:@"music.youtube"]) {
        return @"youtube_music";
    }

    NSArray<NSString *> *browsers = @[
        @"chrome", @"msedge", @"edge", @"firefox", @"brave", @"opera",
        @"vivaldi", @"arc", @"safari", @"webkit", @"chromium", @"orion",
        @"mozilla", @"company.thebrowser", @"_crx_"
    ];
    for (NSString *b in browsers) {
        if ([low containsString:b]) return @"youtube_music";
    }

    NSArray<NSString *> *tokens = [low componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSCharacterSet *hex = [NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdef"];
    for (NSString *tok in tokens) {
        if (tok.length == 16 && [tok rangeOfCharacterFromSet:hex.invertedSet].location == NSNotFound) {
            return @"youtube_music";
        }
    }
    return @"none";
}

// ---- Monotonic Per-Track Timeline Tracker ------------------------------------------------
@interface TimelineTracker : NSObject
@property (nonatomic, copy, nullable) NSString *trackKey;
@property (nonatomic, assign) bool playing;
@property (nonatomic, assign) int durS;
@property (nonatomic, assign) double posF;
@property (nonatomic, assign) double anchorMono;
@property (nonatomic, assign) double lastRawPos;
@property (nonatomic, assign) bool hasLastRawUpd;
@property (nonatomic, assign) double lastRawUpd;

- (void)reset;
- (void)updateWithTrackKey:(NSString *)trackKey
                   playing:(bool)playing
                   rawPosS:(double)rawPosS
                   rawDurS:(double)rawDurS
                 hasUpdUtc:(bool)hasUpdUtc
                 rawUpdUtc:(double)rawUpdUtc
                   nowMono:(double)nowMono
                    nowUtc:(double)nowUtc
                    outPos:(int *)outPos
                    outDur:(int *)outDur;
@end

@implementation TimelineTracker

- (void)reset {
    self.trackKey = nil;
    self.playing = false;
    self.durS = 0;
    self.posF = 0.0;
    self.anchorMono = 0.0;
    self.lastRawPos = 0.0;
    self.hasLastRawUpd = false;
    self.lastRawUpd = 0.0;
}

- (void)updateWithTrackKey:(NSString *)trackKey
                   playing:(bool)playing
                   rawPosS:(double)rawPosS
                   rawDurS:(double)rawDurS
                 hasUpdUtc:(bool)hasUpdUtc
                 rawUpdUtc:(double)rawUpdUtc
                   nowMono:(double)nowMono
                    nowUtc:(double)nowUtc
                    outPos:(int *)outPos
                    outDur:(int *)outDur {
    if (rawPosS < 0.0) rawPosS = 0.0;
    bool valid_dur = (rawDurS > 0.0 && rawDurS <= MAX_DURATION_S);

    if (!self.trackKey || ![self.trackKey isEqualToString:trackKey]) {
        self.trackKey = trackKey;
        self.durS = valid_dur ? (int)llround(rawDurS) : 0;
        self.playing = playing;

        double est = rawPosS;
        if (playing && hasUpdUtc) {
            double delta = nowUtc - rawUpdUtc;
            if (delta >= 0.0 && delta < 3600.0) est += delta;
        }
        if (self.durS > 0 && est > (double)self.durS) est = (double)self.durS;
        self.posF = (est < 0.0) ? 0.0 : est;
        self.anchorMono = nowMono;
        self.lastRawPos = rawPosS;
        self.hasLastRawUpd = hasUpdUtc;
        self.lastRawUpd = rawUpdUtc;
        *outPos = (int)self.posF;
        *outDur = self.durS;
        return;
    }

    if (valid_dur) {
        int new_dur = (int)llround(rawDurS);
        if (self.durS == 0) {
            self.durS = new_dur;
        } else if (!playing) {
            int thr = (int)(0.15 * (double)self.durS);
            if (thr < 10) thr = 10;
            if (abs(new_dur - self.durS) <= thr) {
                self.durS = new_dur;
            }
        } else {
            self.durS = new_dur;
        }
    }

    if (self.playing) {
        double elapsed = nowMono - self.anchorMono;
        if (elapsed > 0.0) self.posF += elapsed;
    }
    self.anchorMono = nowMono;

    bool raw_pos_changed = fabs(rawPosS - self.lastRawPos) >= 1.5;
    bool raw_upd_changed = hasUpdUtc && (!self.hasLastRawUpd || fabs(rawUpdUtc - self.lastRawUpd) >= 0.5);
    bool is_fresh = hasUpdUtc && ((nowUtc - rawUpdUtc) >= -5.0 && (nowUtc - rawUpdUtc) <= 3.0);

    double candidate = rawPosS;
    if (playing && hasUpdUtc) {
        double delta = nowUtc - rawUpdUtc;
        if (delta >= 0.0 && delta < 3600.0) candidate += delta;
    }

    if (self.playing && !playing) {
        if ((raw_pos_changed && is_fresh) || (!hasUpdUtc && raw_pos_changed)) {
            self.posF = rawPosS;
        }
    } else if (!self.playing && playing) {
        if (is_fresh && (raw_upd_changed || raw_pos_changed)) {
            self.posF = candidate;
        } else if (!hasUpdUtc && raw_pos_changed) {
            self.posF = rawPosS;
        }
    } else {
        if (!hasUpdUtc) {
            if (raw_pos_changed && (!playing || fabs(rawPosS - self.posF) >= 2.5)) {
                self.posF = rawPosS;
            }
        } else if (raw_pos_changed && (raw_upd_changed || !playing) &&
                   (!playing || is_fresh || fabs(candidate - self.posF) >= 2.5)) {
            self.posF = candidate;
        }
    }

    self.playing = playing;
    self.lastRawPos = rawPosS;
    self.hasLastRawUpd = hasUpdUtc;
    self.lastRawUpd = rawUpdUtc;

    if (self.posF < 0.0) self.posF = 0.0;
    if (self.durS > 0 && self.posF > (double)self.durS) self.posF = (double)self.durS;

    *outPos = (int)self.posF;
    *outDur = self.durS;
}
@end

// ---- Built-In RFC6455 Client + TCP Probe -------------------------------------------------
static int tcp_connect_with_timeout(const char *host, int port, int timeout_ms) {
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *rp = res; rp != NULL; rp = rp->ai_next) {
        int s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (s < 0) continue;

        int flags = fcntl(s, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(s, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(s, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            fd = s;
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd = { .fd = s, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr > 0) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    fd = s;
                    break;
                }
            }
        }
        close(s);
    }
    freeaddrinfo(res);

    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    return fd;
}

static bool tcp_probe(const char *host, int port, int timeout_ms) {
    if (!host || !host[0]) return false;
    int fd = tcp_connect_with_timeout(host, port, timeout_ms);
    if (fd >= 0) {
        close(fd);
        return true;
    }
    return false;
}

static bool parse_discovery_reply(const uint8_t *buf, size_t len,
                                  char *out_ip, size_t ip_len, int *out_port) {
    if (!buf || len == 0 || !out_ip || ip_len == 0 || !out_port) return false;
    NSData *data = [NSData dataWithBytes:buf length:len];
    id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![obj isKindOfClass:[NSDictionary class]]) return false;

    NSDictionary *dict = (NSDictionary *)obj;
    id app = dict[@"app"];
    id ip = dict[@"ip"];
    if (![app isKindOfClass:[NSString class]] || ![app isEqualToString:@"desk_media_controller"]) {
        return false;
    }
    if (![ip isKindOfClass:[NSString class]]) return false;
    const char *ip_c = [(NSString *)ip UTF8String];
    struct in_addr ina;
    if (!ip_c || inet_pton(AF_INET, ip_c, &ina) != 1) return false;

    int port = 80;
    id jport = dict[@"port"];
    if ([jport isKindOfClass:[NSNumber class]]) {
        int p = [(NSNumber *)jport intValue];
        if (p > 0 && p <= 65535) port = p;
    }
    snprintf(out_ip, ip_len, "%s", ip_c);
    *out_port = port;
    return true;
}

static bool discover_controller(char *out_ip, size_t ip_len, int *out_port, int timeout_ms) {
    int fds[16];
    struct sockaddr_in bcasts[16];
    int nfds = 0;

    struct ifaddrs *iflist = NULL;
    if (getifaddrs(&iflist) == 0) {
        for (struct ifaddrs *ifa = iflist; ifa != NULL && nfds < 16; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;

            int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (sock < 0) continue;
            set_nonblock_cloexec(sock);
            int yes = 1;
            (void)setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));

            struct sockaddr_in local_sa;
            memcpy(&local_sa, ifa->ifa_addr, sizeof(local_sa));
            local_sa.sin_port = 0;
            if (bind(sock, (struct sockaddr *)&local_sa, sizeof(local_sa)) != 0) {
                close(sock);
                continue;
            }

            struct sockaddr_in bcast_sa;
            memset(&bcast_sa, 0, sizeof(bcast_sa));
            bcast_sa.sin_family = AF_INET;
            bcast_sa.sin_port = htons(DISCOVERY_PORT);
            if ((ifa->ifa_flags & IFF_BROADCAST) && ifa->ifa_broadaddr &&
                ifa->ifa_broadaddr->sa_family == AF_INET) {
                bcast_sa.sin_addr = ((struct sockaddr_in *)ifa->ifa_broadaddr)->sin_addr;
            } else {
                bcast_sa.sin_addr.s_addr = htonl(INADDR_BROADCAST);
            }

            fds[nfds] = sock;
            bcasts[nfds] = bcast_sa;
            nfds++;
        }
        freeifaddrs(iflist);
    }

    if (nfds == 0) {
        int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock >= 0) {
            set_nonblock_cloexec(sock);
            int yes = 1;
            (void)setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
            struct sockaddr_in local_sa = {
                .sin_family = AF_INET,
                .sin_port = 0,
                .sin_addr.s_addr = htonl(INADDR_ANY),
            };
            if (bind(sock, (struct sockaddr *)&local_sa, sizeof(local_sa)) == 0) {
                fds[0] = sock;
                memset(&bcasts[0], 0, sizeof(bcasts[0]));
                bcasts[0].sin_family = AF_INET;
                bcasts[0].sin_port = htons(DISCOVERY_PORT);
                bcasts[0].sin_addr.s_addr = htonl(INADDR_BROADCAST);
                nfds = 1;
            } else {
                close(sock);
            }
        }
    }

    if (nfds == 0) return false;

    const size_t req_len = sizeof(DISCOVERY_REQ) - 1U;
    struct sockaddr_in g_bcast = {
        .sin_family = AF_INET,
        .sin_port = htons(DISCOVERY_PORT),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    for (int i = 0; i < nfds; i++) {
        (void)sendto(fds[i], DISCOVERY_REQ, req_len, 0,
                     (struct sockaddr *)&bcasts[i], sizeof(bcasts[i]));
        if (bcasts[i].sin_addr.s_addr != g_bcast.sin_addr.s_addr) {
            (void)sendto(fds[i], DISCOVERY_REQ, req_len, 0,
                         (struct sockaddr *)&g_bcast, sizeof(g_bcast));
        }
    }

    bool found = false;
    bool resent = false;
    double start = mono_now_s();
    double deadline = start + ((double)timeout_ms / 1000.0);

    while (!found && !g_stop) {
        double now = mono_now_s();
        if (now >= deadline) break;
        if (!resent && (now - start) >= 0.35 && timeout_ms >= 600) {
            resent = true;
            for (int i = 0; i < nfds; i++) {
                (void)sendto(fds[i], DISCOVERY_REQ, req_len, 0,
                             (struct sockaddr *)&bcasts[i], sizeof(bcasts[i]));
            }
        }

        struct pollfd pfds[16];
        for (int i = 0; i < nfds; i++) {
            pfds[i] = (struct pollfd){ .fd = fds[i], .events = POLLIN, .revents = 0 };
        }
        int rem_ms = (int)ceil((deadline - now) * 1000.0);
        if (rem_ms > 200) rem_ms = 200;
        if (rem_ms < 1) rem_ms = 1;
        int pr = poll(pfds, (nfds_t)nfds, rem_ms);
        if (pr <= 0) continue;

        uint8_t rx[512];
        for (int i = 0; i < nfds; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            ssize_t n = recvfrom(fds[i], rx, sizeof(rx), 0, NULL, NULL);
            if (n > 0 && parse_discovery_reply(rx, (size_t)n, out_ip, ip_len, out_port)) {
                found = true;
                break;
            }
        }
    }

    for (int i = 0; i < nfds; i++) {
        close(fds[i]);
    }
    return found;
}

static bool write_all(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

@interface WsConn : NSObject
@property (nonatomic, assign) int fd;
@property (nonatomic, strong) NSMutableData *rx_buf;
@end

@implementation WsConn
- (instancetype)init {
    self = [super init];
    if (self) {
        _fd = -1;
        _rx_buf = [NSMutableData data];
    }
    return self;
}
@end

static bool ws_send_frame(WsConn *ws, uint8_t opcode, const uint8_t *payload, size_t len) {
    if (!ws || ws.fd < 0) return false;
    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80 | (opcode & 0x0F));
    if (len < 126) {
        hdr[hlen++] = (uint8_t)(0x80 | len);
    } else if (len <= 0xFFFF) {
        hdr[hlen++] = 0x80 | 126;
        hdr[hlen++] = (uint8_t)((len >> 8) & 0xFF);
        hdr[hlen++] = (uint8_t)(len & 0xFF);
    } else {
        hdr[hlen++] = 0x80 | 127;
        uint64_t l64 = (uint64_t)len;
        for (int shift = 56; shift >= 0; shift -= 8) {
            hdr[hlen++] = (uint8_t)((l64 >> shift) & 0xFF);
        }
    }
    uint8_t mask[4];
    arc4random_buf(mask, sizeof(mask));
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;

    NSMutableData *frame = [NSMutableData dataWithLength:hlen + len];
    uint8_t *dst = (uint8_t *)frame.mutableBytes;
    memcpy(dst, hdr, hlen);
    for (size_t i = 0; i < len; i++) {
        dst[hlen + i] = payload[i] ^ mask[i & 3];
    }
    return write_all(ws.fd, dst, hlen + len);
}

static bool ws_send_text(WsConn *ws, NSString *text) {
    NSData *d = [text dataUsingEncoding:NSUTF8StringEncoding];
    return ws_send_frame(ws, WS_OP_TEXT, (const uint8_t *)d.bytes, d.length);
}

static bool ws_send_binary(WsConn *ws, NSData *data) {
    return ws_send_frame(ws, WS_OP_BIN, (const uint8_t *)data.bytes, data.length);
}

static bool ws_send_ping(WsConn *ws, const char *tag) {
    return ws_send_frame(ws, WS_OP_PING, (const uint8_t *)tag, strlen(tag));
}

static bool ws_read_exact(WsConn *ws, uint8_t *out, size_t n, int timeout_ms) {
    double deadline = mono_now_s() + (double)timeout_ms / 1000.0;
    while (ws.rx_buf.length < n) {
        double rem_s = deadline - mono_now_s();
        if (rem_s <= 0.0) return false;
        struct pollfd pfd = { .fd = ws.fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)ceil(rem_s * 1000.0));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) return false;

        uint8_t tmp[4096];
        ssize_t got = recv(ws.fd, tmp, sizeof(tmp), 0);
        if (got <= 0) return false;
        [ws.rx_buf appendBytes:tmp length:(NSUInteger)got];
    }
    memcpy(out, ws.rx_buf.bytes, n);
    [ws.rx_buf replaceBytesInRange:NSMakeRange(0, n) withBytes:NULL length:0];
    return true;
}

static bool ws_recv_frame(WsConn *ws, uint8_t *out_opcode, NSMutableData *out_payload, int timeout_ms) {
    [out_payload setLength:0];
    uint8_t h[2];
    if (!ws_read_exact(ws, h, 2, timeout_ms)) return false;

    uint8_t opcode = h[0] & 0x0F;
    bool masked = (h[1] & 0x80) != 0;
    uint64_t len = h[1] & 0x7F;
    if (len == 126) {
        uint8_t ext[2];
        if (!ws_read_exact(ws, ext, 2, timeout_ms)) return false;
        len = ((uint64_t)ext[0] << 8) | ext[1];
    } else if (len == 127) {
        uint8_t ext[8];
        if (!ws_read_exact(ws, ext, 8, timeout_ms)) return false;
        len = 0;
        for (int i = 0; i < 8; i++) len = (len << 8) | ext[i];
    }
    if (len > MAX_WS_FRAME) return false;

    uint8_t mask[4] = {0};
    if (masked && !ws_read_exact(ws, mask, 4, timeout_ms)) return false;

    if (len > 0) {
        [out_payload setLength:(NSUInteger)len];
        uint8_t *buf = (uint8_t *)out_payload.mutableBytes;
        if (!ws_read_exact(ws, buf, (size_t)len, timeout_ms)) return false;
        if (masked) {
            for (size_t i = 0; i < (size_t)len; i++) buf[i] ^= mask[i & 3];
        }
    }

    if (opcode == WS_OP_PING) {
        if (!ws_send_frame(ws, WS_OP_PONG, (const uint8_t *)out_payload.bytes, out_payload.length)) {
            return false;
        }
    } else if (opcode == WS_OP_CLOSE) {
        return false;
    }
    *out_opcode = opcode;
    return true;
}

static bool ws_connect(WsConn *ws, const char *host, int port, const char *path, NSString **out_err) {
    ws.fd = tcp_connect_with_timeout(host, port, 5000);
    ws.rx_buf = [NSMutableData data];
    if (ws.fd < 0) {
        if (out_err) *out_err = @"TCP connect failed";
        return false;
    }

    uint8_t nonce[16];
    arc4random_buf(nonce, sizeof(nonce));
    NSString *key = [[NSData dataWithBytes:nonce length:sizeof(nonce)] base64EncodedStringWithOptions:0];
    NSData *accept_src = [[key stringByAppendingString:kWsGuid] dataUsingEncoding:NSASCIIStringEncoding];
    NSString *expected = [sha1_digest(accept_src) base64EncodedStringWithOptions:0];

    NSString *host_hdr = (port == 80)
        ? [NSString stringWithUTF8String:host]
        : [NSString stringWithFormat:@"%s:%d", host, port];
    NSString *req = [NSString stringWithFormat:
        @"GET %s HTTP/1.1\r\n"
        @"Host: %@\r\n"
        @"Upgrade: websocket\r\n"
        @"Connection: Upgrade\r\n"
        @"Sec-WebSocket-Key: %@\r\n"
        @"Sec-WebSocket-Version: 13\r\n\r\n",
        path, host_hdr, key];
    NSData *req_data = [req dataUsingEncoding:NSASCIIStringEncoding];
    if (!write_all(ws.fd, (const uint8_t *)req_data.bytes, req_data.length)) {
        close(ws.fd);
        ws.fd = -1;
        if (out_err) *out_err = @"Handshake write failed";
        return false;
    }

    NSData *delim = [@"\r\n\r\n" dataUsingEncoding:NSASCIIStringEncoding];
    NSRange found = NSMakeRange(NSNotFound, 0);
    double deadline = mono_now_s() + 5.0;
    while (ws.rx_buf.length <= 8192) {
        found = [ws.rx_buf rangeOfData:delim options:0 range:NSMakeRange(0, ws.rx_buf.length)];
        if (found.location != NSNotFound) break;

        double rem = deadline - mono_now_s();
        if (rem <= 0.0) break;
        struct pollfd pfd = { .fd = ws.fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)ceil(rem * 1000.0));
        if (pr <= 0) break;

        uint8_t tmp[2048];
        ssize_t got = recv(ws.fd, tmp, sizeof(tmp), 0);
        if (got <= 0) break;
        [ws.rx_buf appendBytes:tmp length:(NSUInteger)got];
    }

    if (found.location == NSNotFound) {
        close(ws.fd);
        ws.fd = -1;
        if (out_err) *out_err = @"EOF or timeout during WebSocket handshake";
        return false;
    }

    NSString *hdr = [[NSString alloc] initWithData:[ws.rx_buf subdataWithRange:NSMakeRange(0, found.location)]
                                          encoding:NSISOLatin1StringEncoding];
    [ws.rx_buf replaceBytesInRange:NSMakeRange(0, found.location + 4) withBytes:NULL length:0];

    NSArray<NSString *> *lines = [hdr componentsSeparatedByString:@"\r\n"];
    if (lines.count == 0 || ![lines[0] containsString:@"101"]) {
        close(ws.fd);
        ws.fd = -1;
        if (out_err) {
            *out_err = [NSString stringWithFormat:@"WebSocket upgrade rejected: %@", lines.firstObject ?: @"empty"];
        }
        return false;
    }

    NSString *got_accept = @"";
    for (NSUInteger i = 1; i < lines.count; i++) {
        NSRange col = [lines[i] rangeOfString:@":"];
        if (col.location == NSNotFound) continue;
        NSString *k = [[lines[i] substringToIndex:col.location]
            stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]].lowercaseString;
        if ([k isEqualToString:@"sec-websocket-accept"]) {
            got_accept = [[lines[i] substringFromIndex:col.location + 1]
                stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            break;
        }
    }
    if (![got_accept isEqualToString:expected]) {
        close(ws.fd);
        ws.fd = -1;
        if (out_err) *out_err = @"Invalid Sec-WebSocket-Accept header";
        return false;
    }
    return true;
}

static void ws_close(WsConn *ws) {
    if (!ws || ws.fd < 0) return;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(ws.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)ws_send_frame(ws, WS_OP_CLOSE, (const uint8_t *)"", 0);
    close(ws.fd);
    ws.fd = -1;
}

// ---- media-control Child Process & Fallback Queries --------------------------------------
static NSString *find_executable(NSString *name) {
    NSArray<NSString *> *common = @[
        [@"/opt/homebrew/bin" stringByAppendingPathComponent:name],
        [@"/usr/local/bin" stringByAppendingPathComponent:name],
    ];
    for (NSString *cand in common) {
        if (access(cand.UTF8String, X_OK) == 0) return cand;
    }
    const char *path_env = getenv("PATH");
    if (!path_env) return nil;
    NSString *path_str = [NSString stringWithUTF8String:path_env];
    for (NSString *dir in [path_str componentsSeparatedByString:@":"]) {
        if (dir.length == 0) continue;
        NSString *cand = [dir stringByAppendingPathComponent:name];
        if (access(cand.UTF8String, X_OK) == 0) return cand;
    }
    return nil;
}

static int spawn_media_control_stream(NSString *mc_path, pid_t *out_pid) {
    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) return -1;

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pfd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&actions, pfd[0]);
    posix_spawn_file_actions_addclose(&actions, pfd[1]);

    char *argv_exec[4];
    argv_exec[0] = (char *)mc_path.UTF8String;
    argv_exec[1] = (char *)"stream";
    argv_exec[2] = (char *)"--no-diff";
    argv_exec[3] = NULL;

    pid_t pid = -1;
    int rc = posix_spawn(&pid, mc_path.UTF8String, &actions, NULL, argv_exec, *_NSGetEnviron());
    posix_spawn_file_actions_destroy(&actions);
    close(pfd[1]);

    if (rc != 0 || pid <= 0) {
        close(pfd[0]);
        *out_pid = -1;
        return -1;
    }

    set_nonblock_cloexec(pfd[0]);
    *out_pid = pid;
    return pfd[0];
}

static void stop_child_process(pid_t *pid_ptr, int *fd_ptr) {
    if (fd_ptr && *fd_ptr >= 0) {
        close(*fd_ptr);
        *fd_ptr = -1;
    }
    if (pid_ptr && *pid_ptr > 0) {
        pid_t pid = *pid_ptr;
        *pid_ptr = -1;
        kill(pid, SIGTERM);
        int status = 0;
        for (int i = 0; i < 20; i++) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid || w < 0) return;
            usleep(25000);
        }
        kill(pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
    }
}

static NSString *run_cmd_capture(const char *path, char *const argv_exec[], double timeout_s) {
    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) return @"";

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pfd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&actions, pfd[0]);
    posix_spawn_file_actions_addclose(&actions, pfd[1]);

    pid_t pid = -1;
    int rc = posix_spawn(&pid, path, &actions, NULL, argv_exec, *_NSGetEnviron());
    posix_spawn_file_actions_destroy(&actions);
    close(pfd[1]);

    if (rc != 0 || pid <= 0) {
        close(pfd[0]);
        return @"";
    }

    set_nonblock_cloexec(pfd[0]);
    NSMutableData *buf = [NSMutableData data];
    double deadline = mono_now_s() + timeout_s;

    while (true) {
        double rem = deadline - mono_now_s();
        if (rem <= 0.0) {
            kill(pid, SIGKILL);
            break;
        }
        struct pollfd p = { .fd = pfd[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&p, 1, (int)ceil(rem * 1000.0));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            kill(pid, SIGKILL);
            break;
        }
        uint8_t tmp[4096];
        ssize_t n = read(pfd[0], tmp, sizeof(tmp));
        if (n > 0) {
            [buf appendBytes:tmp length:(NSUInteger)n];
        } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            break;
        }
    }
    close(pfd[0]);
    int status = 0;
    (void)waitpid(pid, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0 && buf.length > 0) {
        NSString *s = [[NSString alloc] initWithData:buf encoding:NSUTF8StringEncoding];
        return [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] ?: @"";
    }
    return @"";
}

static bool parse_iso8601_utc(id ts_obj, double *out_utc_s) {
    if ([ts_obj isKindOfClass:[NSNumber class]]) {
        double v = [(NSNumber *)ts_obj doubleValue];
        if (v > 1e9) {
            *out_utc_s = v;
            return true;
        }
        return false;
    }
    if (![ts_obj isKindOfClass:[NSString class]]) return false;
    NSString *s = (NSString *)ts_obj;
    if (s.length == 0) return false;

    static NSISO8601DateFormatter *fmt_frac = nil;
    static NSISO8601DateFormatter *fmt_plain = nil;
    if (!fmt_frac) {
        fmt_frac = [[NSISO8601DateFormatter alloc] init];
        fmt_frac.formatOptions = NSISO8601DateFormatWithInternetDateTime | NSISO8601DateFormatWithFractionalSeconds;
        fmt_plain = [[NSISO8601DateFormatter alloc] init];
        fmt_plain.formatOptions = NSISO8601DateFormatWithInternetDateTime;
    }
    NSDate *dt = [fmt_frac dateFromString:s] ?: [fmt_plain dateFromString:s];
    if (!dt) return false;
    *out_utc_s = dt.timeIntervalSince1970;
    return true;
}

@interface ParsedMcState : NSObject
@property (nonatomic, assign) bool valid;
@property (nonatomic, copy) NSString *title;
@property (nonatomic, copy) NSString *artist;
@property (nonatomic, copy) NSString *source;
@property (nonatomic, copy) NSString *track_key;
@property (nonatomic, copy) NSString *combined_id;
@property (nonatomic, assign) bool playing;
@property (nonatomic, assign) double raw_pos_s;
@property (nonatomic, assign) double raw_dur_s;
@property (nonatomic, assign) bool has_upd_utc;
@property (nonatomic, assign) double raw_upd_utc_s;
@end

@implementation ParsedMcState
@end

// art_action: -1 = unchanged, 0 = clear, 1 = updated `out_rgb565`
static ParsedMcState *parse_media_control_line(NSString *line,
                                               NSString *__strong *io_art_key,
                                               bool *io_art_loaded,
                                               int *out_art_action,
                                               NSData *__strong *out_rgb565) {
    ParsedMcState *st = [[ParsedMcState alloc] init];
    *out_art_action = -1;
    *out_rgb565 = nil;

    NSData *json_data = [line dataUsingEncoding:NSUTF8StringEncoding];
    if (!json_data) return st;

    id root = [NSJSONSerialization JSONObjectWithData:json_data options:0 error:nil];
    if (![root isKindOfClass:[NSDictionary class]]) return st;

    NSDictionary *obj = (NSDictionary *)root;
    NSDictionary *d = ([obj[@"payload"] isKindOfClass:[NSDictionary class]]) ? obj[@"payload"] : obj;
    id title_obj = d[@"title"];
    if (![title_obj isKindOfClass:[NSString class]] || ((NSString *)title_obj).length == 0) {
        if (*io_art_key != nil) {
            *io_art_key = nil;
            *io_art_loaded = false;
            *out_art_action = 0;
        }
        return st;
    }

    NSDictionary *app_dict = [d[@"application"] isKindOfClass:[NSDictionary class]] ? d[@"application"] : nil;
    NSString *bundle = [d[@"bundleIdentifier"] isKindOfClass:[NSString class]] ? d[@"bundleIdentifier"] :
                       ([app_dict[@"bundleIdentifier"] isKindOfClass:[NSString class]] ? app_dict[@"bundleIdentifier"] : @"");
    NSString *parent = [d[@"parentApplicationBundleIdentifier"] isKindOfClass:[NSString class]]
        ? d[@"parentApplicationBundleIdentifier"] : @"";
    NSString *client = [d[@"client"] isKindOfClass:[NSString class]] ? d[@"client"] :
                       ([app_dict[@"name"] isKindOfClass:[NSString class]] ? app_dict[@"name"] : @"");
    int pid = [d[@"processIdentifier"] respondsToSelector:@selector(intValue)] ? [d[@"processIdentifier"] intValue] : 0;

    NSString *webapp_hint = @"";
    for (NSString *cand in @[parent, bundle]) {
        if ([cand.lowercaseString hasPrefix:@"com.apple.safari.webapp."]) {
            webapp_hint = resolve_macos_webapp_hint(cand, pid);
            break;
        }
    }

    NSMutableArray<NSString *> *id_parts = [NSMutableArray array];
    for (NSString *p in @[webapp_hint, parent, bundle, client]) {
        if (p.length > 0) [id_parts addObject:p];
    }
    NSString *combined_id = [id_parts componentsJoinedByString:@" "];

    NSString *title = (NSString *)title_obj;
    NSString *artist = [d[@"artist"] isKindOfClass:[NSString class]] ? d[@"artist"] : @"";

    bool playing = false;
    id playing_obj = d[@"playing"];
    if ([playing_obj isKindOfClass:[NSNumber class]]) {
        playing = [(NSNumber *)playing_obj boolValue];
    } else if ([d[@"state"] isKindOfClass:[NSString class]]) {
        playing = [[(NSString *)d[@"state"] lowercaseString] isEqualToString:@"playing"];
    } else if ([d[@"playbackRate"] isKindOfClass:[NSNumber class]]) {
        playing = [(NSNumber *)d[@"playbackRate"] doubleValue] > 0.0;
    }

    double dur_f = [d[@"duration"] isKindOfClass:[NSNumber class]] ? [(NSNumber *)d[@"duration"] doubleValue] : 0.0;
    if (dur_f < 0.0) dur_f = 0.0;

    id elap_obj = [d[@"elapsedTime"] isKindOfClass:[NSNumber class]] ? d[@"elapsedTime"] : d[@"elapsed"];
    double pos_f = [elap_obj isKindOfClass:[NSNumber class]] ? [(NSNumber *)elap_obj doubleValue] : 0.0;
    if (pos_f < 0.0) pos_f = 0.0;

    double upd_utc = 0.0;
    bool has_upd = parse_iso8601_utc(d[@"timestamp"], &upd_utc);

    NSString *app_key = (parent.length > 0) ? parent : (bundle.length > 0 ? bundle : client);
    NSString *track_key = [NSString stringWithFormat:@"%@\n%@\n%@", app_key, title, artist];

    st.valid = true;
    st.title = title;
    st.artist = artist;
    st.source = classify_source(combined_id, title);
    st.track_key = track_key;
    st.combined_id = combined_id;
    st.playing = playing;
    st.raw_pos_s = pos_f;
    st.raw_dur_s = dur_f;
    st.has_upd_utc = has_upd;
    st.raw_upd_utc_s = upd_utc;

    NSString *b64 = [d[@"artworkData"] isKindOfClass:[NSString class]] ? d[@"artworkData"] : nil;
    bool has_b64 = (b64 && b64.length > 0);
    if (![*io_art_key isEqualToString:track_key] || (!*io_art_loaded && has_b64)) {
        *io_art_key = track_key;
        if (has_b64) {
            NSData *raw_img = [[NSData alloc] initWithBase64EncodedString:b64 options:NSDataBase64DecodingIgnoreUnknownCharacters];
            NSData *rgb565 = convert_image_to_rgb565(raw_img);
            if (rgb565) {
                *out_art_action = 1;
                *out_rgb565 = rgb565;
                *io_art_loaded = true;
            } else {
                *out_art_action = 0;
                *io_art_loaded = false;
            }
        } else {
            *out_art_action = 0;
            *io_art_loaded = false;
        }
    }
    return st;
}

static NSData *download_url_bytes(NSString *url_str) {
    NSURL *url = [NSURL URLWithString:url_str];
    if (!url) return nil;
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url
                                                       cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                   timeoutInterval:3.0];
    [req setValue:@"DeskMediaController/1.0" forHTTPHeaderField:@"User-Agent"];

    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block NSData *result = nil;
    NSURLSessionDataTask *task = [[NSURLSession sharedSession] dataTaskWithRequest:req
        completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
            (void)resp;
            if (!err && data.length > 0 && data.length <= 2000000) {
                result = data;
            }
            dispatch_semaphore_signal(sem);
        }];
    [task resume];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3.2 * NSEC_PER_SEC)));
    return result;
}

static void poll_osascript_fallback(NSString *cached_procs,
                                    TimelineTracker *timeline,
                                    double now_mono,
                                    double now_utc,
                                    NSString **io_art_key,
                                    int *out_art_action,
                                    NSData **out_rgb565,
                                    NSString **out_title,
                                    NSString **out_artist,
                                    NSString **out_source,
                                    bool *out_playing,
                                    int *out_pos,
                                    int *out_dur) {
    *out_art_action = -1;
    *out_rgb565 = nil;
    *out_title = @"";
    *out_artist = @"";
    *out_source = @"none";
    *out_playing = false;
    *out_pos = 0;
    *out_dur = 0;

    bool has_spotify = ([cached_procs containsString:@"/Spotify"] || [cached_procs containsString:@"\nSpotify"]);
    NSMutableArray<NSString *> *browsers = [NSMutableArray array];
    NSDictionary<NSString *, NSString *> *browser_map = @{
        @"/Google Chrome": @"Google Chrome",
        @"/Arc": @"Arc",
        @"/Brave Browser": @"Brave Browser",
        @"/Microsoft Edge": @"Microsoft Edge",
    };
    for (NSString *marker in browser_map) {
        if ([cached_procs containsString:marker]) [browsers addObject:browser_map[marker]];
    }
    bool has_safari = [cached_procs containsString:@"/Safari"];

    if (!has_spotify && browsers.count == 0 && !has_safari) {
        [timeline reset];
        if (*io_art_key != nil) {
            *io_art_key = nil;
            *out_art_action = 0;
        }
        return;
    }

    NSMutableString *script = [NSMutableString stringWithString:@"set tSep to ASCII character 9\nset outText to \"\"\n"];
    if (has_spotify) {
        [script appendString:
            @"try\ntell application \"Spotify\"\nset artU to \"\"\n"
            @"try\nset artU to (artwork url of current track) as string\nend try\n"
            @"set outText to outText & linefeed & \"SP\" & tSep "
            @"& (player state as string) & tSep & (name of current track) & tSep "
            @"& (artist of current track) & tSep & (round (player position)) & tSep "
            @"& (round ((duration of current track) / 1000)) & tSep & artU\n"
            @"end tell\nend try\n"];
    }
    for (NSString *br in browsers) {
        [script appendFormat:
            @"try\ntell application \"%@\"\nset ytHit to false\n"
            @"repeat with w in windows\nrepeat with t in tabs of w\n"
            @"if URL of t contains \"music.youtube.com\" then\n"
            @"set outText to outText & linefeed & \"YT\" & tSep & \"%@\" & tSep & (title of t)\n"
            @"set ytHit to true\nexit repeat\nend if\nend repeat\n"
            @"if ytHit then exit repeat\nend repeat\nend tell\nend try\n", br, br];
    }
    if (has_safari) {
        [script appendString:
            @"try\ntell application \"Safari\"\nset ytHit to false\n"
            @"repeat with w in windows\nrepeat with t in tabs of w\n"
            @"if URL of t contains \"music.youtube.com\" then\n"
            @"set outText to outText & linefeed & \"YT\" & tSep & \"Safari\" & tSep & (name of t)\n"
            @"set ytHit to true\nexit repeat\nend if\nend repeat\n"
            @"if ytHit then exit repeat\nend repeat\nend tell\nend try\n"];
    }
    [script appendString:@"return outText"];

    char *osa_argv[] = { (char *)"/usr/bin/osascript", (char *)"-e", (char *)script.UTF8String, NULL };
    NSString *osa_raw = run_cmd_capture("/usr/bin/osascript", osa_argv, 2.5);

    bool sp_valid = false, sp_play = false;
    int sp_pos = 0, sp_dur = 0;
    NSString *sp_title = @"", *sp_artist = @"", *sp_art = @"";
    bool yt_valid = false;
    NSString *yt_title = @"";

    for (NSString *line in [osa_raw componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSArray<NSString *> *parts = [line componentsSeparatedByString:@"\t"];
        if (parts.count == 0) continue;
        if ([parts[0] isEqualToString:@"SP"] && parts.count >= 7) {
            sp_play = [[parts[1] lowercaseString] isEqualToString:@"playing"];
            sp_title = [parts[2] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            sp_artist = [parts[3] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            sp_pos = [parts[4] intValue];
            sp_dur = [parts[5] intValue];
            sp_art = [parts[6] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            sp_valid = (sp_title.length > 0);
        } else if ([parts[0] isEqualToString:@"YT"] && parts.count >= 3 && !yt_valid) {
            NSString *t = [parts[2] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            if (t.length > 0) {
                if ([t hasSuffix:@" - YouTube Music"]) {
                    t = [[t substringToIndex:t.length - 16]
                        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
                }
                yt_title = t;
                yt_valid = true;
            }
        }
    }

    if (sp_valid && (sp_play || !yt_valid)) {
        *out_title = sp_title;
        *out_artist = sp_artist;
        *out_source = @"spotify";
        *out_playing = sp_play;
        NSString *tkey = [NSString stringWithFormat:@"spotify\n%@\n%@", sp_title, sp_artist];
        [timeline updateWithTrackKey:tkey playing:sp_play rawPosS:(double)sp_pos rawDurS:(double)sp_dur
                           hasUpdUtc:false rawUpdUtc:0.0 nowMono:now_mono nowUtc:now_utc
                              outPos:out_pos outDur:out_dur];
        NSString *new_ak = sp_art.length > 0 ? sp_art : tkey;
        if (![*io_art_key isEqualToString:new_ak]) {
            *io_art_key = new_ak;
            if (sp_art.length > 0) {
                NSData *rgb = convert_image_to_rgb565(download_url_bytes(sp_art));
                if (rgb) {
                    *out_art_action = 1;
                    *out_rgb565 = rgb;
                } else {
                    *out_art_action = 0;
                }
            } else {
                *out_art_action = 0;
            }
        }
    } else if (yt_valid) {
        *out_title = yt_title;
        *out_artist = @"YouTube Music";
        *out_source = @"youtube_music";
        *out_playing = true;
        NSString *tkey = [NSString stringWithFormat:@"youtube_music\n%@", yt_title];
        [timeline updateWithTrackKey:tkey playing:true rawPosS:0.0 rawDurS:0.0
                           hasUpdUtc:false rawUpdUtc:0.0 nowMono:now_mono nowUtc:now_utc
                              outPos:out_pos outDur:out_dur];
        if (*io_art_key != nil && ![*io_art_key isEqualToString:tkey]) {
            *io_art_key = tkey;
            *out_art_action = 0;
        } else {
            *io_art_key = tkey;
        }
    } else {
        [timeline reset];
        if (*io_art_key != nil) {
            *io_art_key = nil;
            *out_art_action = 0;
        }
    }
}

// ---- Active Session ----------------------------------------------------------------------
static void read_volume_with_fallback(double now, bool force_refresh,
                                      double *io_osa_ts, int *io_osa_vol, int *io_osa_muted,
                                      int *out_vol, int *out_muted) {
    read_coreaudio_volume(out_vol, out_muted);
    if (*out_vol >= 0 && *out_muted >= 0) {
        return;
    }
    if (force_refresh || *io_osa_ts <= 0.0 || (now - *io_osa_ts) >= 3.0) {
        *io_osa_ts = now;
        char *argv_v[] = {
            (char *)"/usr/bin/osascript",
            (char *)"-e",
            (char *)"get {output volume, output muted} of (get volume settings)",
            NULL
        };
        NSString *raw = run_cmd_capture("/usr/bin/osascript", argv_v, 1.5);
        NSArray<NSString *> *parts = [raw componentsSeparatedByString:@","];
        if (parts.count >= 2) {
            NSString *v_s = [parts[0] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            NSString *m_s = [parts[1] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]].lowercaseString;
            if (v_s.length > 0) *io_osa_vol = [v_s intValue];
            *io_osa_muted = [m_s isEqualToString:@"true"] ? 1 : 0;
        }
    }
    if (*out_vol < 0) *out_vol = *io_osa_vol;
    if (*out_muted < 0) *out_muted = *io_osa_muted;
}

static NSString *build_media_json_ns(NSString *title, NSString *artist, NSString *source,
                                     bool playing, int pos, int dur, int vol, int muted,
                                     NSString *host_name) {
    NSMutableDictionary *d = [NSMutableDictionary dictionaryWithCapacity:9];
    d[@"title"] = title ?: @"";
    d[@"artist"] = artist ?: @"";
    d[@"source"] = source ?: @"none";
    d[@"playing"] = playing ? @YES : @NO;
    d[@"position"] = @(pos);
    d[@"duration"] = @(dur);
    if (vol >= 0) d[@"volume"] = @(vol);
    if (muted >= 0) d[@"muted"] = (muted != 0) ? @YES : @NO;
    if (host_name.length > 0) d[@"host"] = host_name;
    NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
    return json ? [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] : @"{}";
}

static void run_active_session(AppConfig *cfg, const char *host, int port) {
    NSString *mc_bin = find_executable(@"media-control");
    NSString *host_name = get_local_host_name();
    if (!cfg.quiet) {
        printf("Connecting to ws://%s:%d/ws/media ...\n", host, port);
        fflush(stdout);
    }

    WsConn *ws = [[WsConn alloc] init];
    NSString *err = nil;
    if (!ws_connect(ws, host, port, "/ws/media", &err)) {
        if (!cfg.quiet) {
            printf("[standby] Disconnected (%s)\n", err.UTF8String ?: "connect failed");
            fflush(stdout);
        }
        return;
    }
    if (!cfg.quiet) {
        printf("Connected! Syncing live media state (mode=%s).\n",
               mc_bin ? "media-control stream" : "osascript");
        fflush(stdout);
    }

    int mc_fd = -1;
    if (mc_bin) {
        mc_fd = spawn_media_control_stream(mc_bin, &g_mc_pid);
    }

    NSMutableData *mc_buf = [NSMutableData data];
    NSMutableData *rx_payload = [NSMutableData data];
    TimelineTracker *timeline = [[TimelineTracker alloc] init];

    ParsedMcState *mc_state = nil;

    NSString *cur_title = @"";
    NSString *cur_artist = @"";
    NSString *cur_source = @"none";
    bool cur_playing = false;
    int cur_pos = 0;
    int cur_dur = 0;

    bool has_last_sent = false;
    NSString *last_title = @"";
    NSString *last_artist = @"";
    NSString *last_source = @"none";
    bool last_playing = false;
    int last_pos = 0;
    int last_dur = 0;
    int last_vol = -2;
    int last_muted = -2;

    NSString *art_key = nil;
    bool art_loaded = true;
    int pending_art_action = -1;
    NSData *pending_rgb565 = nil;
    NSData *last_art_hash = nil;

    double last_pos_sync = 0.0;
    double last_ble_check = mono_now_s();
    double last_ping = mono_now_s();
    double last_pong = mono_now_s();
    double last_media_poll = 0.0;
    double last_ps_check = 0.0;
    NSString *cached_procs = @"";
    double last_osa_vol_check = 0.0;
    int osa_vol = -1, osa_muted = -1;
    double fast_wake_1 = 0.0, fast_wake_2 = 0.0;
    NSString *disconnect_reason = nil;

    while (!g_stop) {
        @autoreleasepool {
            double now = mono_now_s();
            double now_utc = utc_now_s();

            bool force_ble_check = false;
            if (g_ble_pipe[0] >= 0) {
                uint8_t tmp[16];
                if (read(g_ble_pipe[0], tmp, sizeof(tmp)) > 0) {
                    drain_pipe(g_ble_pipe[0]);
                    force_ble_check = true;
                }
            }

            if (!cfg.no_ble_gate && (force_ble_check || (now - last_ble_check) >= 3.0)) {
                last_ble_check = now;
                if (!is_ble_connected(cfg.ble_name)) {
                    if (!cfg.quiet) {
                        printf("[standby] Bluetooth link dropped -> returning to standby.\n");
                        fflush(stdout);
                    }
                    break;
                }
            }

            if ((now - last_ping) >= 8.0) {
                if (!ws_send_ping(ws, "dmc")) {
                    disconnect_reason = @"WebSocket ping send failed";
                    break;
                }
                last_ping = now;
            }
            if ((now - last_pong) > 16.0) {
                disconnect_reason = @"WebSocket ping timeout";
                break;
            }

            bool force_media = false;
            if (fast_wake_1 > 0.0 && now >= fast_wake_1) {
                force_media = true;
                fast_wake_1 = 0.0;
            }
            if (fast_wake_2 > 0.0 && now >= fast_wake_2) {
                force_media = true;
                fast_wake_2 = 0.0;
            }

            if (mc_fd >= 0) {
                if (mc_state && mc_state.valid) {
                    cur_title = mc_state.title;
                    cur_artist = mc_state.artist;
                    cur_source = mc_state.source;
                    cur_playing = mc_state.playing;
                    [timeline updateWithTrackKey:mc_state.track_key
                                         playing:mc_state.playing
                                         rawPosS:mc_state.raw_pos_s
                                         rawDurS:mc_state.raw_dur_s
                                       hasUpdUtc:mc_state.has_upd_utc
                                       rawUpdUtc:mc_state.raw_upd_utc_s
                                         nowMono:now
                                          nowUtc:now_utc
                                          outPos:&cur_pos
                                          outDur:&cur_dur];
                } else {
                    [timeline reset];
                    cur_title = @"";
                    cur_artist = @"";
                    cur_source = @"none";
                    cur_playing = false;
                    cur_pos = 0;
                    cur_dur = 0;
                }
            } else {
                double gap = cur_playing ? fmax(cfg.interval, 2.5) : 5.0;
                if (force_media || (now - last_media_poll) >= gap) {
                    last_media_poll = now;
                    if ((now - last_ps_check) >= 10.0 || cached_procs.length == 0) {
                        char *ps_argv[] = { (char *)"/bin/ps", (char *)"-Ax", (char *)"-o", (char *)"comm=", NULL };
                        cached_procs = run_cmd_capture("/bin/ps", ps_argv, 1.5);
                        last_ps_check = now;
                    }
                    int art_act = -1;
                    NSData *art_rgb = nil;
                    poll_osascript_fallback(cached_procs, timeline, now, now_utc,
                                            &art_key, &art_act, &art_rgb,
                                            &cur_title, &cur_artist, &cur_source,
                                            &cur_playing, &cur_pos, &cur_dur);
                    if (art_act >= 0) {
                        pending_art_action = art_act;
                        pending_rgb565 = art_rgb;
                    }
                }
            }

            int vol = -1, muted = -1;
            read_volume_with_fallback(now, force_media,
                                      &last_osa_vol_check, &osa_vol, &osa_muted,
                                      &vol, &muted);

            int pos_diff = abs(cur_pos - last_pos);
            bool mchanged = !has_last_sent ||
                            ![cur_title isEqualToString:last_title] ||
                            ![cur_artist isEqualToString:last_artist] ||
                            ![cur_source isEqualToString:last_source] ||
                            (cur_playing != last_playing) ||
                            (muted != last_muted) ||
                            (vol != last_vol) ||
                            (cur_dur != last_dur);

            if (!has_last_sent || mchanged || pos_diff > 2 || (now - last_pos_sync) >= 4.0) {
                NSString *json = build_media_json_ns(cur_title, cur_artist, cur_source,
                                                     cur_playing, cur_pos, cur_dur, vol, muted, host_name);
                if (!ws_send_text(ws, json)) {
                    disconnect_reason = @"WebSocket send failed";
                    break;
                }
                if ((!has_last_sent || mchanged) && !cfg.quiet) {
                    printf("[sync] %s | %s | %s - %s | vol=%d%% muted=%s\n",
                           cur_playing ? "PLAYING" : "PAUSED",
                           cur_source.UTF8String ?: "none",
                           cur_title.length ? cur_title.UTF8String : "(none)",
                           cur_artist.UTF8String ?: "",
                           vol,
                           (muted > 0) ? "True" : "False");
                    fflush(stdout);
                }
                has_last_sent = true;
                last_title = cur_title;
                last_artist = cur_artist;
                last_source = cur_source;
                last_playing = cur_playing;
                last_pos = cur_pos;
                last_dur = cur_dur;
                last_vol = vol;
                last_muted = muted;
                last_pos_sync = now;
            }

            if (pending_art_action == 0) {
                pending_art_action = -1;
                pending_rgb565 = nil;
                if (last_art_hash != nil) {
                    if (!ws_send_binary(ws, [NSData data])) {
                        disconnect_reason = @"WebSocket clear art failed";
                        break;
                    }
                    if (!cfg.quiet) {
                        printf("[art] Cleared artwork\n");
                        fflush(stdout);
                    }
                    last_art_hash = nil;
                }
            } else if (pending_art_action == 1 && pending_rgb565 != nil) {
                NSData *rgb = pending_rgb565;
                pending_art_action = -1;
                pending_rgb565 = nil;
                NSData *h = sha1_digest(rgb);
                if (!last_art_hash || ![last_art_hash isEqualToData:h]) {
                    if (!ws_send_binary(ws, rgb)) {
                        disconnect_reason = @"WebSocket send art failed";
                        break;
                    }
                    if (!cfg.quiet) {
                        printf("[art] Sent 84x84 RGB565 (%lu B)\n", (unsigned long)rgb.length);
                        fflush(stdout);
                    }
                    last_art_hash = h;
                }
            }

            double wait_s = cur_playing ? 1.0 : 2.5;
            double now2 = mono_now_s();
            if (fast_wake_1 > now2 && (fast_wake_1 - now2) < wait_s) wait_s = fast_wake_1 - now2;
            if (fast_wake_2 > now2 && (fast_wake_2 - now2) < wait_s) wait_s = fast_wake_2 - now2;
            if (wait_s < 0.02) wait_s = 0.02;

            struct pollfd pfds[4];
            nfds_t nfds = 0;
            int idx_ws = (int)nfds; pfds[nfds++] = (struct pollfd){ .fd = ws.fd, .events = POLLIN, .revents = 0 };
            int idx_sig = -1;
            if (g_sig_pipe[0] >= 0) {
                idx_sig = (int)nfds; pfds[nfds++] = (struct pollfd){ .fd = g_sig_pipe[0], .events = POLLIN, .revents = 0 };
            }
            int idx_ble = -1;
            if (g_ble_pipe[0] >= 0) {
                idx_ble = (int)nfds; pfds[nfds++] = (struct pollfd){ .fd = g_ble_pipe[0], .events = POLLIN, .revents = 0 };
            }
            int idx_mc = -1;
            if (mc_fd >= 0) {
                idx_mc = (int)nfds; pfds[nfds++] = (struct pollfd){ .fd = mc_fd, .events = POLLIN, .revents = 0 };
            }

            int poll_ms = (ws.rx_buf.length > 0) ? 0 : (int)ceil(wait_s * 1000.0);
            int pr = poll(pfds, nfds, poll_ms);
            if (pr < 0 && errno == EINTR) continue;

            if (idx_sig >= 0 && (pfds[idx_sig].revents & POLLIN)) {
                break;
            }
            (void)idx_ble;

            if (ws.rx_buf.length > 0 || (pfds[idx_ws].revents & (POLLIN | POLLERR | POLLHUP))) {
                uint8_t op = 0;
                if (!ws_recv_frame(ws, &op, rx_payload, 2000)) {
                    disconnect_reason = @"WebSocket closed by peer";
                    break;
                }
                if (op == WS_OP_PONG) {
                    last_pong = mono_now_s();
                } else if (op == WS_OP_PING) {
                    last_pong = mono_now_s();
                } else if (op == WS_OP_TEXT) {
                    last_pong = mono_now_s();
                    NSData *act_pat = [@"\"action\"" dataUsingEncoding:NSASCIIStringEncoding];
                    if ([rx_payload rangeOfData:act_pat options:0 range:NSMakeRange(0, rx_payload.length)].location != NSNotFound) {
                        double t = mono_now_s();
                        fast_wake_1 = t + 0.08;
                        fast_wake_2 = t + 0.30;
                    }
                }
            }

            if (idx_mc >= 0 && (pfds[idx_mc].revents & (POLLIN | POLLHUP | POLLERR))) {
                uint8_t chunk[32768];
                ssize_t n = 0;
                while ((n = read(mc_fd, chunk, sizeof(chunk))) > 0) {
                    [mc_buf appendBytes:chunk length:(NSUInteger)n];
                }
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    stop_child_process(&g_mc_pid, &mc_fd);
                }

                uint8_t lf = '\n';
                NSData *lf_data = [NSData dataWithBytes:&lf length:1];
                while (mc_buf.length > 0) {
                    NSRange r = [mc_buf rangeOfData:lf_data options:0 range:NSMakeRange(0, mc_buf.length)];
                    if (r.location == NSNotFound) break;
                    NSData *line_data = [mc_buf subdataWithRange:NSMakeRange(0, r.location)];
                    [mc_buf replaceBytesInRange:NSMakeRange(0, r.location + 1) withBytes:NULL length:0];

                    NSString *line_s = [[NSString alloc] initWithData:line_data encoding:NSUTF8StringEncoding];
                    line_s = [line_s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
                    if (!line_s || line_s.length == 0) continue;

                    int art_act = -1;
                    NSData *art_rgb = nil;
                    ParsedMcState *parsed = parse_media_control_line(line_s, &art_key, &art_loaded, &art_act, &art_rgb);
                    if (cfg.debug && parsed.valid && !cfg.quiet) {
                        printf("[dbg] id='%s' -> src=%s raw=(%.1f/%.1f)\n",
                               parsed.combined_id.UTF8String ?: "",
                               parsed.source.UTF8String ?: "none",
                               parsed.raw_pos_s,
                               parsed.raw_dur_s);
                        fflush(stdout);
                    }
                    mc_state = parsed.valid ? parsed : nil;
                    if (art_act >= 0) {
                        pending_art_action = art_act;
                        pending_rgb565 = art_rgb;
                    }
                }
            }
        }
    }

    stop_child_process(&g_mc_pid, &mc_fd);
    ws_close(ws);
    if (disconnect_reason && !cfg.quiet && !g_stop) {
        printf("[standby] Disconnected (%s)\n", disconnect_reason.UTF8String);
        fflush(stdout);
    }
}

static void standby_sleep(double secs) {
    double deadline = mono_now_s() + (secs > 0.05 ? secs : 0.05);
    while (!g_stop) {
        double rem = deadline - mono_now_s();
        if (rem <= 0.0) break;
        struct pollfd pfds[2];
        nfds_t n = 0;
        if (g_sig_pipe[0] >= 0) pfds[n++] = (struct pollfd){ .fd = g_sig_pipe[0], .events = POLLIN, .revents = 0 };
        if (g_ble_pipe[0] >= 0) pfds[n++] = (struct pollfd){ .fd = g_ble_pipe[0], .events = POLLIN, .revents = 0 };
        if (n == 0) {
            usleep((useconds_t)(rem * 1e6));
            break;
        }
        int pr = poll(pfds, n, (int)ceil(rem * 1000.0));
        if (pr > 0) {
            drain_pipe(g_ble_pipe[0]);
            break; // Wake immediately on BLE device change or signal
        }
    }
}

static double next_backoff(double cur_s, double max_idle_s) {
    if (cur_s < 6.0 && max_idle_s > cur_s) {
        return (6.0 < max_idle_s) ? 6.0 : max_idle_s;
    }
    return max_idle_s;
}

int main(int argc, char *const argv[]) {
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        init_ipc_pipes();

        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);

        AppConfig *cfg = parse_args(argc, argv);
        if (cfg.check_ble) {
            return print_ble_diagnostics(cfg.ble_name);
        }

        const char *pinned_host = NULL;
        if (cfg.host && cfg.host[0] && strcasecmp(cfg.host, "auto") != 0) {
            pinned_host = cfg.host;
        }
        char active_host[64] = {0};
        int active_port = cfg.port;
        if (pinned_host) {
            snprintf(active_host, sizeof(active_host), "%s", pinned_host);
        }

        if (!cfg.no_ble_gate) {
            setup_ble_notifications();
        }

        double poll_s = 3.0;
        double max_idle_s = (cfg.idle_poll > 2.0) ? cfg.idle_poll : 2.0;
        const char *last_phase = "";

        while (!g_stop) {
            @autoreleasepool {
                bool ble_ok = cfg.no_ble_gate ? true : is_ble_connected(cfg.ble_name);
                if (!ble_ok) {
                    if (strcmp(last_phase, "wait_ble") != 0 && !cfg.quiet) {
                        printf("[standby] Waiting for Bluetooth '%s' (idle poll %.0fs)...\n",
                               cfg.ble_name.UTF8String ?: DEFAULT_BLE_NAME, max_idle_s);
                        fflush(stdout);
                        last_phase = "wait_ble";
                    }
                    standby_sleep(poll_s);
                    poll_s = next_backoff(poll_s, max_idle_s);
                    continue;
                }

                bool resolved = false;
                if (active_host[0] && tcp_probe(active_host, active_port, 600)) {
                    resolved = true;
                } else if (pinned_host && strcmp(active_host, pinned_host) != 0 &&
                           tcp_probe(pinned_host, cfg.port, 600)) {
                    snprintf(active_host, sizeof(active_host), "%s", pinned_host);
                    active_port = cfg.port;
                    resolved = true;
                } else {
                    char disc_ip[64] = {0};
                    int disc_port = cfg.port;
                    if (discover_controller(disc_ip, sizeof(disc_ip), &disc_port, 900) &&
                        tcp_probe(disc_ip, disc_port, 600)) {
                        if (!cfg.quiet && strcmp(active_host, disc_ip) != 0) {
                            printf("[discover] Found controller at %s:%d\n", disc_ip, disc_port);
                            fflush(stdout);
                        }
                        snprintf(active_host, sizeof(active_host), "%s", disc_ip);
                        active_port = disc_port;
                        resolved = true;
                    }
                }

                if (!resolved) {
                    if (strcmp(last_phase, "wait_wifi") != 0 && !cfg.quiet) {
                        const char *prefix = cfg.no_ble_gate ? "Waiting" : "BLE active; discovering";
                        if (pinned_host) {
                            printf("[standby] %s controller (tried %s + UDP auto-discovery)...\n",
                                   prefix, pinned_host);
                        } else {
                            printf("[standby] %s controller via UDP auto-discovery...\n", prefix);
                        }
                        fflush(stdout);
                        last_phase = "wait_wifi";
                    }
                    double wait_s = (ble_ok && poll_s > 3.0) ? 3.0 : poll_s;
                    standby_sleep(wait_s);
                    poll_s = next_backoff(poll_s, max_idle_s);
                    continue;
                }

                poll_s = 3.0;
                run_active_session(cfg, active_host, active_port);
                last_phase = "";
                if (!g_stop) {
                    standby_sleep(1.5);
                }
            }
        }

        stop_child_process(&g_mc_pid, NULL);
        if (!cfg.quiet) {
            printf("\nStopped.\n");
        }
        return 0;
    }
}
