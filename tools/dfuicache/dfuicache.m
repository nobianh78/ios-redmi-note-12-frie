// DarwinFire dfuicache (/usr/bin/zprint):
//   zprint seed            - seed /private/var dirs (85 dirs w/ uid/gid/mode) + iOS 16.7.16 (20H392) prefs
//   zprint [rebuild]       - register /Applications/*.app + /var/staged_system_apps/*.app with LaunchServices
//   zprint boot            - seed + wait for lsd + register all apps
//   zprint list            - list registered apps in LaunchServices
//   zprint launch <bid>    - open an app by CFBundleIdentifier
// Built by .github/workflows/dfuicache.yml (iOS SDK), ad-hoc signed with entitlements.plist.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/arm/thread_status.h>
#include <mach-o/dyld_images.h>
#include <notify.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

@interface LSApplicationProxy : NSObject
- (NSString *)applicationIdentifier;
- (NSURL *)bundleURL;
@end

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dict;
- (BOOL)registerApplication:(NSURL *)url;
- (BOOL)_LSPrivateRebuildApplicationDatabasesForSystemApps:(BOOL)system internal:(BOOL)internal user:(BOOL)user;
- (BOOL)openApplicationWithBundleID:(NSString *)bundleID;
- (NSArray *)allApplications;
- (NSArray *)allInstalledApplications;
@end

static void out(NSString *s)
{
    fprintf(stdout, "%s\n", s.UTF8String);
    fflush(stdout);
}

struct SeedDir {
    const char *rel;
    uid_t uid;
    gid_t gid;
    mode_t mode;
};

// Derived from UniXNU-merlinx out/merlinx_data_seed.json (85 dirs, exact uid/gid/mode)
static const struct SeedDir kSeedDirs[] = {
    { "Keychains", 64, 0, 0755 },
    { "Managed Preferences", 0, 0, 0755 },
    { "MobileAsset", 0, 0, 0755 },
    { "MobileDevice", 0, 0, 0755 },
    { "MobileSoftwareUpdate", 0, 0, 0755 },
    { "PersonaVolumes", 0, 0, 0755 },
    { "containers", 0, 0, 0755 },
    { "containers/Bundle", 0, 0, 0755 },
    { "containers/Bundle/Application", 0, 0, 0755 },
    { "containers/Data", 0, 0, 0755 },
    { "containers/Data/System", 0, 0, 0755 },
    { "containers/Data/Application", 0, 0, 0755 },
    { "containers/Data/SystemGroup", 0, 0, 0755 },
    { "containers/Data/InternalDaemon", 0, 0, 0755 },
    { "containers/Data/PluginKitPlugin", 0, 0, 0755 },
    { "containers/Data/Temp", 0, 0, 0755 },
    { "containers/Shared", 0, 0, 0755 },
    { "containers/Shared/SystemGroup", 0, 0, 0755 },
    { "containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache", 0, 0, 0755 },
    { "containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library", 0, 0, 0755 },
    { "containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches", 0, 0, 0755 },
    { "containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache", 0, 0, 0755 },
    { "containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library", 0, 0, 0755 },
    { "containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches", 0, 0, 0755 },
    { "containers/Temp", 0, 0, 0755 },
    { "db", 0, 0, 0755 },
    { "db/dslocal", 0, 0, 0755 },
    { "db/dslocal/nodes", 0, 0, 0755 },
    { "db/dslocal/nodes/Default", 0, 0, 0755 },
    { "db/dslocal/nodes/Default/users", 0, 0, 0700 },
    { "db/dslocal/nodes/Default/groups", 0, 0, 0755 },
    { "db/dslocal/nodes/Default/config", 0, 0, 0755 },
    { "db/timezone", 0, 0, 0755 },
    { "db/diagnostics", 0, 0, 0755 },
    { "db/uuidtext", 0, 0, 0755 },
    { "db/com.apple.xpc.launchd", 0, 0, 0755 },
    { "db/com.apple.xpc.launchd/disabled", 0, 0, 0755 },
    { "db/com.apple.xpc.launchd/system", 0, 0, 0755 },
    { "db/com.apple.xpc.launchd/user", 0, 0, 0755 },
    { "db/com.apple.xpc.launchd/log", 0, 0, 0755 },
    { "db/lsd", 501, 501, 0775 },
    { "dmd", 0, 0, 0755 },
    { "empty", 0, 0, 0555 },
    { "folders", 0, 0, 0755 },
    { "hardware", 0, 0, 0755 },
    { "installd", 0, 0, 0755 },
    { "installd/Library", 0, 0, 0755 },
    { "installd/Library/Caches", 0, 0, 0755 },
    { "keybags", 0, 0, 0700 },
    { "keybags/backup", 0, 0, 0700 },
    { "Library", 0, 0, 0755 },
    { "local", 0, 0, 0755 },
    { "lock", 0, 0, 0755 },
    { "logs", 0, 0, 0755 },
    { "log", 0, 0, 0755 },
    { "log/com.apple.xpc.launchd", 0, 0, 0755 },
    { "mobile", 501, 501, 0755 },
    { "mobile/Containers", 501, 501, 0755 },
    { "mobile/Containers/Data", 501, 501, 0755 },
    { "mobile/Containers/Data/Application", 501, 501, 0755 },
    { "mobile/Containers/Data/InternalDaemon", 501, 501, 0755 },
    { "mobile/Containers/Data/PluginKitPlugin", 501, 501, 0755 },
    { "mobile/Containers/Shared", 501, 501, 0755 },
    { "mobile/Containers/Shared/AppGroup", 501, 501, 0755 },
    { "mobile/Documents", 501, 501, 0755 },
    { "mobile/Library", 501, 501, 0755 },
    { "mobile/Library/Caches", 501, 501, 0755 },
    { "mobile/Library/Caches/com.apple.LaunchServices", 501, 501, 0755 },
    { "mobile/Library/Caches/com.apple.IconsCache", 501, 501, 0755 },
    { "mobile/Library/Application Support", 501, 501, 0755 },
    { "mobile/Library/Logs", 501, 501, 0755 },
    { "mobile/Library/Logs/CrashReporter", 501, 501, 0755 },
    { "mobile/Library/Preferences", 501, 501, 0755 },
    { "mobile/Library/SpringBoard", 501, 501, 0755 },
    { "mobile/Library/ControlCenter", 501, 501, 0755 },
    { "mobile/Library/BulletinBoard", 501, 501, 0755 },
    { "mobile/Media", 501, 501, 0755 },
    { "mobile/tmp", 501, 501, 0755 },
    { "msgs", 0, 0, 0755 },
    { "networkd", 0, 0, 0755 },
    { "preboot", 0, 0, 0755 },
    { "preferences", 0, 0, 0755 },
    { "root", 0, 0, 0750 },
    { "root/Library", 0, 0, 0755 },
    { "root/Library/Preferences", 0, 0, 0755 },
    { "run", 0, 0, 0755 },
    { "spool", 0, 0, 0755 },
    { "tmp", 0, 0, 01777 },
    { "vm", 0, 0, 0755 },
    { "wireless", 0, 0, 0755 },
};

static void write_plist(NSString *rel, uid_t uid, gid_t gid, mode_t mode, NSDictionary *dict)
{
    NSString *full = [@"/private/var" stringByAppendingPathComponent:rel];
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:dict
                                                              format:NSPropertyListBinaryFormat_v1_0
                                                             options:0
                                                               error:nil];
    if (!data) {
        return;
    }
    [data writeToFile:full atomically:YES];
    chown(full.UTF8String, uid, gid);
    chmod(full.UTF8String, mode);
}

static BOOL unpack_zlib_file(const char *src_path, const char *dst_path, uid_t uid, gid_t gid, mode_t mode, size_t *out_sz)
{
    FILE *fi = fopen(src_path, "rb");
    if (!fi) return NO;
    uint64_t raw_len = 0;
    if (fread(&raw_len, 1, 8, fi) != 8 || raw_len == 0 || raw_len > 32ULL * 1024ULL * 1024ULL) {
        fclose(fi);
        return NO;
    }
    int fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) {
        fclose(fi);
        return NO;
    }
    static uint8_t inbuf[32768];
    static uint8_t outbuf[32768];
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit(&strm) != Z_OK) {
        close(fd);
        fclose(fi);
        return NO;
    }
    size_t total = 0;
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
        size_t nr = fread(inbuf, 1, sizeof(inbuf), fi);
        if (nr == 0) {
            rc = Z_DATA_ERROR;
            break;
        }
        strm.next_in = inbuf;
        strm.avail_in = (uInt)nr;
        do {
            strm.next_out = outbuf;
            strm.avail_out = sizeof(outbuf);
            rc = inflate(&strm, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) break;
            size_t have = sizeof(outbuf) - strm.avail_out;
            if (have > 0) {
                if (write(fd, outbuf, have) != (ssize_t)have) {
                    rc = Z_ERRNO;
                    break;
                }
                total += have;
            }
        } while (strm.avail_out == 0 && rc == Z_OK);
        if (rc != Z_OK && rc != Z_STREAM_END) break;
    }
    inflateEnd(&strm);
    close(fd);
    fclose(fi);
    if (rc != Z_STREAM_END || total != (size_t)raw_len) {
        unlink(dst_path);
        return NO;
    }
    chown(dst_path, uid, gid);
    chmod(dst_path, mode);
    if (out_sz) *out_sz = total;
    return YES;
}

static void seed_prebaked_ls_csstore(void)
{
    // Pre-baked container metadata & compressed .csstore blobs stored in unused DemoApp dummy files
    NSString *metaSrc = @"/Applications/DemoApp.app/LaunchImage-800-Portrait-736h@3x.png";
    const char *sysSrc  = "/Applications/DemoApp.app/LaunchImage-700@2x.png";
    const char *mainSrc = "/Applications/DemoApp.app/LaunchImage-800-667h@2x.png";
    NSData *metaData = [NSData dataWithContentsOfFile:metaSrc];
    if (!metaData || metaData.length < 64) return;
    NSDictionary *meta = [NSPropertyListSerialization propertyListWithData:metaData options:0 format:nil error:nil];
    NSString *uuid = [meta isKindOfClass:[NSDictionary class]] ? meta[@"MCMMetadataUUID"] : nil;
    if (![uuid isKindOfClass:[NSString class]] || uuid.length < 8) return;

    NSString *base = [@"/private/var/mobile/Containers/Data/InternalDaemon" stringByAppendingPathComponent:uuid];
    NSString *caches = [base stringByAppendingPathComponent:@"Library/Caches"];
    NSString *mainDst = [caches stringByAppendingPathComponent:@"com.apple.LaunchServices-4035-v2.csstore"];
    struct stat st;
    if (stat(mainDst.UTF8String, &st) == 0 && st.st_size > 100000) return;

    NSArray<NSString *> *dirs = @[
        base,
        [base stringByAppendingPathComponent:@"Documents"],
        [base stringByAppendingPathComponent:@"Library"],
        caches,
        [caches stringByAppendingPathComponent:@"OpenOperationStaging"],
        [base stringByAppendingPathComponent:@"SystemData"],
        [base stringByAppendingPathComponent:@"tmp"],
    ];
    for (NSString *d in dirs) {
        mkdir(d.UTF8String, 0755);
        chown(d.UTF8String, 501, 501);
        chmod(d.UTF8String, 0755);
    }
    NSString *metaDst = [base stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"];
    [metaData writeToFile:metaDst atomically:NO];
    chown(metaDst.UTF8String, 501, 501);
    chmod(metaDst.UTF8String, 0644);

    NSString *sysDst = [caches stringByAppendingPathComponent:@"SystemDataOnly-com.apple.LaunchServices-4035-v2.csstore"];
    size_t sz1 = 0, sz2 = 0;
    BOOL ok1 = unpack_zlib_file(sysSrc, sysDst.UTF8String, 501, 501, 0660, &sz1);
    BOOL ok2 = unpack_zlib_file(mainSrc, mainDst.UTF8String, 501, 501, 0660, &sz2);
    out([NSString stringWithFormat:@"dfuicache: seeded prebaked LS csstore (%@, sys=%d/%zuB, main=%d/%zuB)",
         uuid, ok1, sz1, ok2, sz2]);
}

static void run_seed(void)
{
    int created = 0;
    size_t n = sizeof(kSeedDirs) / sizeof(kSeedDirs[0]);
    for (size_t i = 0; i < n; i++) {
        char path[512];
        snprintf(path, sizeof(path), "/private/var/%s", kSeedDirs[i].rel);
        if (mkdir(path, kSeedDirs[i].mode) == 0) {
            created++;
        }
        chown(path, kSeedDirs[i].uid, kSeedDirs[i].gid);
        chmod(path, kSeedDirs[i].mode);
    }

    // Unpack pre-baked LaunchServices .csstore FIRST (takes <0.3s, well before lsd spawns!)
    seed_prebaked_ls_csstore();

    NSString *buildVer = @"20H392";
    NSDictionary *migrationDict = @{
        @"LastSystemVersion": buildVer,
        @"DMLastMigrationResults": @{ @"success": @YES, @"buildVersion": buildVer },
        @"DMUserDataDisposition": @{ @"SyntheticDidUpgrade": @NO, @"buildVersion": buildVer },
    };
    write_plist(@"mobile/Library/Preferences/com.apple.DataMigration.plist", 501, 501, 0600, migrationDict);
    write_plist(@"mobile/Library/Preferences/com.apple.migration.plist", 501, 501, 0600, migrationDict);

    write_plist(@"mobile/Library/Preferences/com.apple.purplebuddy.plist", 501, 501, 0600, @{
        @"SetupDone": @YES,
        @"SetupFinishedAllSteps": @YES,
        @"SetupVersion": @11,
        @"SetupState": @"SetupUsingAssistant",
        @"ForceNoBuddy": @YES,
        @"daemonizeNeedsToRun": @NO,
    });
    write_plist(@"mobile/Library/Preferences/com.apple.purplebuddy.notbackedup.plist", 501, 501, 0600, @{
        @"ShouldRunDiagnosticsMiniBuddy": @NO,
        @"ShouldRunHSA2MiniBuddy": @NO,
        @"ShouldRunKeychainSyncMiniBuddy": @NO,
        @"ShouldRunMesaMiniBuddy": @NO,
        @"ShouldRunPaymentMiniBuddy": @NO,
        @"ShouldRunStandardMiniBuddy": @NO,
        @"SilentICDPUpgrade": @NO,
    });
    write_plist(@"mobile/Library/Preferences/com.apple.managedconfiguration.notbackedup.plist", 501, 501, 0600, @{
        @"LockdownActivationIndicatesCloudConfigurationAvailable": @NO,
    });
    write_plist(@"mobile/Library/Preferences/com.apple.springboard.plist", 501, 501, 0600, @{
        @"FBLaunchWatchdogScale": @100.0,
        @"BKNoWatchdogs": @YES,
        @"FBLaunchWatchdogExceptions": @{
            @"com.apple.purplebuddy": @200.0,
            @"com.apple.PosterBoard": @200.0,
            @"com.apple.SpringBoard": @200.0,
        },
        @"MCForceShowCloudConfigurationUI": @NO,
        @"SBDisableAutoDim": @YES,
        @"SBDontDimOrLockOnAC": @YES,
        @"SBDisableIdleSleep": @YES,
        @"SBShowBatteryPercentage": @YES,
    });
    write_plist(@"mobile/Library/Preferences/com.apple.frontboard.plist", 501, 501, 0600, @{
        @"FBLaunchWatchdogScale": @100.0,
    });
    NSDictionary *caPrefs = @{
        @"CAEnableDeepFramebuffer": @NO,
        @"CAEnableFramebufferCompression": @NO,
        @"CAEnableIOSurfaceCompression": @NO,
    };
    write_plist(@"mobile/Library/Preferences/backboardd.plist", 501, 501, 0644, caPrefs);
    write_plist(@"mobile/Library/Preferences/.GlobalPreferences.plist", 501, 501, 0644, caPrefs);
    write_plist(@"root/Library/Preferences/backboardd.plist", 0, 0, 0644, caPrefs);
    write_plist(@"root/Library/Preferences/.GlobalPreferences.plist", 0, 0, 0644, caPrefs);

    // Default Control Center module configuration so CC is populated immediately
    write_plist(@"mobile/Library/ControlCenter/ModuleConfiguration.plist", 501, 501, 0644, @{
        @"version": @2,
        @"module-identifiers": @[
            @"com.apple.control-center.FlashlightModule",
            @"com.apple.mobiletimer.controlcenter.timer",
            @"com.apple.control-center.CalculatorModule",
            @"com.apple.control-center.CameraModule",
        ],
    });

    // Fix permissions on existing System container subdirs (containermanagerd created some 0000)
    // so lsd (UID 501) can persist its .csstore cache across reboots.
    {
        NSFileManager *fm = NSFileManager.defaultManager;
        NSString *sysRoot = @"/private/var/containers/Data/System";
        for (NSString *uuid in [fm contentsOfDirectoryAtPath:sysRoot error:nil]) {
            NSString *cdir = [sysRoot stringByAppendingPathComponent:uuid];
            chmod(cdir.UTF8String, 0755);
            for (NSString *sub in @[@"Library", @"Library/Caches", @"Library/Caches/com.apple.LaunchServices", @"tmp"]) {
                NSString *sp = [cdir stringByAppendingPathComponent:sub];
                struct stat st;
                if (stat(sp.UTF8String, &st) == 0 && S_ISDIR(st.st_mode)) {
                    chmod(sp.UTF8String, 0777);
                }
            }
        }
    }

    // Seed native iOS 16 static wallpaper (.cpbitmap) from SydneyWallpaper.jpg so
    // PBUIWallpaperViewController draws the real wallpaper natively inside SpringBoard
    // (giving real blurred wallpaper in Control Center / Dock / Quick Actions and zero bleed).
    {
        NSString *lockCp = @"/private/var/mobile/Library/SpringBoard/LockBackground.cpbitmap";
        NSString *homeCp = @"/private/var/mobile/Library/SpringBoard/HomeBackground.cpbitmap";
        struct stat st;
        if (stat(lockCp.UTF8String, &st) != 0 || st.st_size < 4096) {
            @try {
                NSString *src = @"/System/Library/PrivateFrameworks/Settings/DisplayAndBrightnessSettings.framework/ContinuousExposeLayout-Light-LTR.ca/assets/SydneyWallpaper.jpg";
                UIImage *img = [UIImage imageWithContentsOfFile:src];
                void *h = dlopen("/System/Library/PrivateFrameworks/PaperBoardUI.framework/PaperBoardUI", RTLD_NOW);
                Class storeCls = h ? NSClassFromString(@"PBUIWallpaperDirectoryDataStore") : Nil;
                if (img && storeCls) {
                    NSURL *sbDir = [NSURL fileURLWithPath:@"/private/var/mobile/Library/SpringBoard" isDirectory:YES];
                    SEL initSel = NSSelectorFromString(@"initWithDirectoryURL:");
                    SEL setSel = NSSelectorFromString(@"setWallpaperImage:forVariant:wallpaperMode:");
                    id rawStore = [storeCls alloc];
                    if ([rawStore respondsToSelector:initSel]) {
                        typedef id (*InitFn)(id, SEL, NSURL *);
                        InitFn initFn = (InitFn)[rawStore methodForSelector:initSel];
                        id store = initFn(rawStore, initSel, sbDir);
                        if (store && [store respondsToSelector:setSel]) {
                            typedef BOOL (*SetImgFn)(id, SEL, UIImage *, NSInteger, NSInteger);
                            SetImgFn fn = (SetImgFn)[store methodForSelector:setSel];
                            BOOL ok0 = fn(store, setSel, img, 0, 0);
                            BOOL ok1 = fn(store, setSel, img, 1, 0);
                            chown(lockCp.UTF8String, 501, 501);
                            chmod(lockCp.UTF8String, 0644);
                            chown(homeCp.UTF8String, 501, 501);
                            chmod(homeCp.UTF8String, 0644);
                            out([NSString stringWithFormat:@"dfuicache: seeded native wallpaper cpbitmap lock=%d home=%d", ok0, ok1]);
                        }
                    }
                }
            } @catch (NSException *ex) {
                out([NSString stringWithFormat:@"dfuicache: wallpaper seed skipped (%@)", ex]);
            }
        }
    }

    out([NSString stringWithFormat:@"dfuicache: seeded %zu dirs (%d new) + 12 prefs (build %@)",
         n, created, buildVer]);
}

static BOOL should_skip_app(NSString *name)
{
    static NSSet *skip = nil;
    if (!skip) {
        skip = [NSSet setWithArray:@[
            // DarwinFire shell tool placeholders in /Applications
            @"DemoApp.app", @"PaperBoard.app", @"ClarityCamera.app",
            @"ClarityPhotos.app", @"PDUIApp.app", @"EventViewService.app",
            // Setup / pre-boot apps that should not hijack Homescreen
            @"PreBoard.app", @"Setup.app", @"CheckerBoard.app", @"CheckerBoardRemoteSetup.app",
        ]];
    }
    return [skip containsObject:name];
}

static int register_dir(LSApplicationWorkspace *ws, NSString *dir, int *okc, int *failc, int *skipc)
{
    NSFileManager *fm = NSFileManager.defaultManager;
    NSArray *names = [[fm contentsOfDirectoryAtPath:dir error:nil]
                      sortedArrayUsingSelector:@selector(compare:)];
    for (NSString *name in names) {
        if (![name hasSuffix:@".app"]) {
            continue;
        }
        if (should_skip_app(name)) {
            (*skipc)++;
            continue;
        }
        NSString *path = [dir stringByAppendingPathComponent:name];
        NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:
                              [path stringByAppendingPathComponent:@"Info.plist"]];
        NSString *bid = info[@"CFBundleIdentifier"];
        if (!bid) {
            (*skipc)++;
            continue;
        }
        NSMutableDictionary *d = [info mutableCopy];
        d[@"ApplicationType"] = @"System";
        d[@"Path"] = path;
        d[@"CFBundleIdentifier"] = bid;
        d[@"IsDeletable"] = @NO;
        d[@"SignerOrganization"] = @"Apple Inc.";
        d[@"CodeInfoIdentifier"] = bid;
        d[@"_LSBundleFlags"] = @0;

        BOOL ok = [ws registerApplicationDictionary:d];
        if (!ok && [ws respondsToSelector:@selector(registerApplication:)]) {
            ok = [ws registerApplication:[NSURL fileURLWithPath:path]];
        }
        if (ok) {
            (*okc)++;
        } else {
            (*failc)++;
            out([NSString stringWithFormat:@"dfuicache: FAIL %@ (%@)", bid, path]);
        }
    }
    return *okc;
}

static int run_register(BOOL rebuild)
{
    LSApplicationWorkspace *ws = [LSApplicationWorkspace defaultWorkspace];
    out([NSString stringWithFormat:@"dfuicache: workspace %@", ws]);
    if (!ws) {
        return 1;
    }
    if (rebuild && [ws respondsToSelector:@selector(_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:)]) {
        BOOL ok = [ws _LSPrivateRebuildApplicationDatabasesForSystemApps:YES internal:YES user:YES];
        out([NSString stringWithFormat:@"dfuicache: rebuild -> %d", ok]);
    }
    int okc = 0, failc = 0, skipc = 0;
    register_dir(ws, @"/Applications", &okc, &failc, &skipc);
    register_dir(ws, @"/var/staged_system_apps", &okc, &failc, &skipc);
    NSArray *apps = [ws respondsToSelector:@selector(allInstalledApplications)] ?
        [ws allInstalledApplications] : [ws allApplications];
    out([NSString stringWithFormat:@"dfuicache: registered %d ok, %d failed, %d skipped; LS now lists %lu apps",
         okc, failc, skipc, (unsigned long)apps.count]);
    return 0;
}

static int run_z64(const char *path, int start_chunk, int end_chunk)
{
    NSData *raw = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path]];
    if (!raw) {
        fprintf(stdout, "Z64_ERR open %s\n", path);
        fflush(stdout);
        return 1;
    }
    uLong orig_crc = crc32(0L, Z_NULL, 0);
    orig_crc = crc32(orig_crc, (const Bytef *)raw.bytes, (uInt)raw.length);
    uLongf comp_cap = compressBound((uLong)raw.length);
    NSMutableData *comp = [NSMutableData dataWithLength:(NSUInteger)comp_cap];
    int rc = compress2((Bytef *)comp.mutableBytes, &comp_cap, (const Bytef *)raw.bytes, (uLong)raw.length, 6);
    if (rc != Z_OK) {
        fprintf(stdout, "Z64_ERR compress %d\n", rc);
        fflush(stdout);
        return 1;
    }
    const size_t kChunk = 768; // -> 1024 base64 chars per line
    int total = (int)((comp_cap + kChunk - 1) / kChunk);
    if (start_chunk < 0) start_chunk = 0;
    if (end_chunk < 0 || end_chunk > total) end_chunk = total;
    fprintf(stdout, "Z64_BEGIN %lu %lu %08lx %d\n",
            (unsigned long)raw.length, (unsigned long)comp_cap, (unsigned long)orig_crc, total);
    fflush(stdout);
    const uint8_t *cb = (const uint8_t *)comp.bytes;
    for (int i = start_chunk; i < end_chunk; i++) {
        size_t off = (size_t)i * kChunk;
        size_t len = (off + kChunk <= comp_cap) ? kChunk : (comp_cap - off);
        uLong ccrc = crc32(0L, cb + off, (uInt)len);
        NSData *slice = [NSData dataWithBytesNoCopy:(void *)(cb + off) length:len freeWhenDone:NO];
        NSString *b64 = [slice base64EncodedStringWithOptions:0];
        fprintf(stdout, "Z64 %d %08lx %s\n", i, (unsigned long)ccrc, b64.UTF8String);
        fflush(stdout);
        usleep(22000); // ~47 KB/s, well under 102 KB/s USB CDC ring limit
    }
    fprintf(stdout, "Z64_END\n");
    fflush(stdout);
    return 0;
}

static int run_sample(pid_t pid, int iters)
{
    mach_port_t task = MACH_PORT_NULL;
    kern_return_t kr = task_for_pid(mach_task_self(), pid, &task);
    if (kr != KERN_SUCCESS) {
        fprintf(stdout, "SAMPLE_ERR task_for_pid(%d)=0x%x\n", pid, kr);
        fflush(stdout);
        return 1;
    }
    struct task_dyld_info dyld_info;
    mach_msg_type_number_t dcnt = TASK_DYLD_INFO_COUNT;
    uint64_t dsc_slide = 0;
    if (task_info(task, TASK_DYLD_INFO, (task_info_t)&dyld_info, &dcnt) == KERN_SUCCESS &&
        dyld_info.all_image_info_addr) {
        struct dyld_all_image_infos aii;
        vm_size_t outsz = 0;
        memset(&aii, 0, sizeof(aii));
        if (vm_read_overwrite(task, (vm_address_t)dyld_info.all_image_info_addr,
                              sizeof(aii), (vm_address_t)&aii, &outsz) == KERN_SUCCESS) {
            dsc_slide = (uint64_t)aii.sharedCacheSlide;
        }
    }
    fprintf(stdout, "SAMPLE_BEGIN pid=%d dsc_slide=0x%llx\n", pid, (unsigned long long)dsc_slide);
    for (int it = 0; it < iters; it++) {
        thread_act_array_t threads = NULL;
        mach_msg_type_number_t tcnt = 0;
        if (task_threads(task, &threads, &tcnt) != KERN_SUCCESS) break;
        for (mach_msg_type_number_t i = 0; i < tcnt; i++) {
            thread_basic_info_data_t bi;
            mach_msg_type_number_t bic = THREAD_BASIC_INFO_COUNT;
            int cpu = -1, rs = -1;
            if (thread_info(threads[i], THREAD_BASIC_INFO, (thread_info_t)&bi, &bic) == KERN_SUCCESS) {
                cpu = bi.cpu_usage;
                rs = bi.run_state;
            }
            arm_thread_state64_t st;
            mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
            memset(&st, 0, sizeof(st));
            if (thread_get_state(threads[i], ARM_THREAD_STATE64, (thread_state_t)&st, &sc) == KERN_SUCCESS) {
                uint64_t pc = (uint64_t)arm_thread_state64_get_pc(st);
                uint64_t lr = (uint64_t)arm_thread_state64_get_lr(st);
                uint64_t fp = (uint64_t)arm_thread_state64_get_fp(st);
                uint64_t bt[10];
                int nb = 0;
                memset(bt, 0, sizeof(bt));
                uint64_t cur_fp = fp;
                for (int d = 0; d < 10 && cur_fp && (cur_fp & 7) == 0; d++) {
                    uint64_t pair[2] = {0, 0};
                    vm_size_t osz = 0;
                    if (vm_read_overwrite(task, (vm_address_t)cur_fp, 16, (vm_address_t)pair, &osz) != KERN_SUCCESS || osz != 16)
                        break;
                    if (!pair[1]) break;
                    bt[nb++] = pair[1] - dsc_slide;
                    if (pair[0] <= cur_fp || pair[0] - cur_fp > 0x100000) break;
                    cur_fp = pair[0];
                }
                if (cpu > 0 || rs == TH_STATE_RUNNING || it == 0) {
                    fprintf(stdout, "S[%d] t%u cpu=%d rs=%d pc=0x%llx lr=0x%llx",
                            it, i, cpu, rs,
                            (unsigned long long)(pc - dsc_slide),
                            (unsigned long long)(lr - dsc_slide));
                    for (int d = 0; d < nb; d++) {
                        fprintf(stdout, " b%d=0x%llx", d + 1, (unsigned long long)bt[d]);
                    }
                    fprintf(stdout, "\n");
                }
            }
            mach_port_deallocate(mach_task_self(), threads[i]);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)threads, tcnt * sizeof(thread_act_t));
        fflush(stdout);
        if (it + 1 < iters) usleep(100000);
    }
    fprintf(stdout, "SAMPLE_END\n");
    fflush(stdout);
    mach_port_deallocate(mach_task_self(), task);
    return 0;
}

typedef CFMutableDictionaryRef (*fn_IOServiceMatching)(const char *);
typedef uint32_t (*fn_IOServiceGetMatchingService)(mach_port_t, CFDictionaryRef);
typedef kern_return_t (*fn_IOServiceOpen)(uint32_t, task_t, uint32_t, uint32_t *);
typedef kern_return_t (*fn_IOServiceClose)(uint32_t);
typedef kern_return_t (*fn_IOConnectCallMethod)(uint32_t, uint32_t, const uint64_t *, uint32_t,
    const void *, size_t, uint64_t *, uint32_t *, void *, size_t *);
typedef kern_return_t (*fn_IORegistryEntryCreateCFProperties)(uint32_t, CFMutableDictionaryRef *,
    CFAllocatorRef, uint32_t);
typedef kern_return_t (*fn_IOObjectRelease)(uint32_t);

struct DFGpuCmd {
    uint32_t op, arg0, arg1, arg2, arg3, color;
    uint64_t job_va;
};
struct DFGpuSubmitHeader {
    uint32_t magic, target_sid, cmd_count, flags;
};
struct DFGpuQuadIn {
    uint32_t kind, flags, src_sid, src_fmt;
    uint64_t src_user_va;
    uint32_t src_w, src_h, src_bpr, reserved;
    uint16_t sc_x0, sc_y0, sc_x1, sc_y1;
    float pos[8];
    float ubo[16];
};
struct DFGpuQuadBatchHeader {
    uint32_t magic, target_sid, quad_count, flags, clear_argb;
    uint32_t dst_w, dst_h, dst_bpr;
    uint64_t dst_user_va;
    uint16_t dirty_x0, dirty_y0, dirty_x1, dirty_y1;
};

static int run_gputest2(int nquads)
{
    if (nquads < 1) nquads = 100;
    if (nquads > 128) nquads = 128;
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!h) { fprintf(stdout, "gputest2: dlopen IOKit failed\n"); return 1; }
    fn_IOServiceMatching pMatch = (fn_IOServiceMatching)dlsym(h, "IOServiceMatching");
    fn_IOServiceGetMatchingService pGet = (fn_IOServiceGetMatchingService)dlsym(h, "IOServiceGetMatchingService");
    fn_IOServiceOpen pOpen = (fn_IOServiceOpen)dlsym(h, "IOServiceOpen");
    fn_IOServiceClose pClose = (fn_IOServiceClose)dlsym(h, "IOServiceClose");
    fn_IOConnectCallMethod pCall = (fn_IOConnectCallMethod)dlsym(h, "IOConnectCallMethod");
    fn_IOObjectRelease pRel = (fn_IOObjectRelease)dlsym(h, "IOObjectRelease");
    uint32_t svc = pGet(0, pMatch("IOAcceleratorES"));
    if (!svc) { fprintf(stdout, "gputest2: IOAcceleratorES not found\n"); return 2; }
    uint32_t conn = 0;
    kern_return_t kr = pOpen(svc, mach_task_self(), 0, &conn);
    pRel(svc);
    if (kr != KERN_SUCCESS) { fprintf(stdout, "gputest2: IOServiceOpen err 0x%x\n", kr); return 3; }

    size_t sz = sizeof(struct DFGpuQuadBatchHeader) + (size_t)nquads * sizeof(struct DFGpuQuadIn);
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    struct DFGpuQuadBatchHeader *hdr = (struct DFGpuQuadBatchHeader *)buf;
    struct DFGpuQuadIn *qs = (struct DFGpuQuadIn *)(buf + sizeof(*hdr));
    hdr->magic = 0x44464732U; /* "DFG2" */
    hdr->target_sid = 0;      /* direct to 1080x2400 LCD FB */
    hdr->quad_count = (uint32_t)nquads;
    hdr->flags = 1U;          /* bit0 = preserve_dst (preload existing UI!) */
    hdr->dirty_x0 = 40; hdr->dirty_y0 = 180; hdr->dirty_x1 = 1039; hdr->dirty_y1 = 1179;

    /* 10x10 grid of alternating solid rounded cards + bilinear textured rounded icons */
    for (int i = 0; i < nquads; i++) {
        int col = i % 10, row = i / 10;
        float x0 = 50.0f + (float)col * 98.0f;
        float y0 = 190.0f + (float)row * 98.0f;
        float x1 = x0 + 88.0f, y1 = y0 + 88.0f;
        float cx = 0.5f * (x0 + x1), cy = 0.5f * (y0 + y1);
        float r = 20.0f;
        float hx = 0.5f * (x1 - x0) - r, hy = 0.5f * (y1 - y0) - r;
        struct DFGpuQuadIn *q = &qs[i];
        q->sc_x0 = 40; q->sc_y0 = 180; q->sc_x1 = 1039; q->sc_y1 = 1179;
        q->pos[0] = x0; q->pos[1] = y0;
        q->pos[2] = x1; q->pos[3] = y0;
        q->pos[4] = x0; q->pos[5] = y1;
        q->pos[6] = x1; q->pos[7] = y1;
        if ((i & 1) == 0) {
            /* Solid premultiplied rounded rect (alpha = 0.85) */
            q->kind = 0; q->flags = 1; /* blend_over */
            float a = 0.85f;
            float cr = ((col * 25) % 255) / 255.0f;
            float cg = ((row * 25) % 255) / 255.0f;
            float cb = 0.90f;
            q->ubo[0] = cr * a; q->ubo[1] = cg * a; q->ubo[2] = cb * a; q->ubo[3] = a;
            q->ubo[4] = cx; q->ubo[5] = cy; q->ubo[6] = hx; q->ubo[7] = hy;
            q->ubo[8] = r;  q->ubo[9] = 1.0f;
        } else {
            /* Textured bilinear rounded icon sampling built-in wallpaper */
            q->kind = 1; q->flags = 1; /* blend_over + bilinear */
            q->src_sid = 0xFFFFFFFFU;  /* DF_GPU_SID_WALL */
            float m00 = 1.0f / (x1 - x0), m11 = 1.0f / (y1 - y0);
            q->ubo[0] = m00; q->ubo[1] = 0.0f; q->ubo[2] = -x0 * m00; q->ubo[3] = 0.0f;
            q->ubo[4] = m11; q->ubo[5] = -y0 * m11; q->ubo[6] = r; q->ubo[7] = 1.0f;
            q->ubo[8] = 1.0f; q->ubo[9] = 1.0f; q->ubo[10] = 1.0f; q->ubo[11] = 1.0f;
            q->ubo[12] = cx; q->ubo[13] = cy; q->ubo[14] = hx; q->ubo[15] = hy;
        }
    }
    uint64_t res[4] = {0};
    uint32_t rcnt = 4;
    uint64_t t0 = mach_absolute_time();
    kr = pCall(conn, 0x104, NULL, 0, buf, sz, res, &rcnt, NULL, NULL);
    uint64_t t1 = mach_absolute_time();
    mach_timebase_info_data_t tb = {1, 1};
    mach_timebase_info(&tb);
    uint64_t us = ((t1 - t0) * tb.numer / tb.denom) / 1000ULL;
    fprintf(stdout, "gputest2: G2 %d quads -> kr=0x%x done=%llu tiler=%llu us frag=%llu us rc=%lld total=%llu us\n",
            nquads, kr, (unsigned long long)res[0], (unsigned long long)res[1],
            (unsigned long long)res[2], (long long)res[3], (unsigned long long)us);
    free(buf);
    pClose(conn);
    fflush(stdout);
    return kr == KERN_SUCCESS ? 0 : 4;
}

static int run_gputest(int draw_rects)
{
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!h) { fprintf(stdout, "gputest: dlopen IOKit failed\n"); return 1; }
    fn_IOServiceMatching pMatch = (fn_IOServiceMatching)dlsym(h, "IOServiceMatching");
    fn_IOServiceGetMatchingService pGet = (fn_IOServiceGetMatchingService)dlsym(h, "IOServiceGetMatchingService");
    fn_IOServiceOpen pOpen = (fn_IOServiceOpen)dlsym(h, "IOServiceOpen");
    fn_IOServiceClose pClose = (fn_IOServiceClose)dlsym(h, "IOServiceClose");
    fn_IOConnectCallMethod pCall = (fn_IOConnectCallMethod)dlsym(h, "IOConnectCallMethod");
    fn_IOObjectRelease pRel = (fn_IOObjectRelease)dlsym(h, "IOObjectRelease");
    uint32_t svc = pGet(0, pMatch("IOAcceleratorES"));
    if (!svc) { fprintf(stdout, "gputest: IOAcceleratorES not found\n"); return 2; }
    uint32_t conn = 0;
    kern_return_t kr = pOpen(svc, mach_task_self(), 0, &conn);
    pRel(svc);
    if (kr != KERN_SUCCESS) { fprintf(stdout, "gputest: IOServiceOpen err 0x%x\n", kr); return 3; }

    uint64_t info[6] = {0};
    uint32_t outCnt = 6;
    kr = pCall(conn, 0x100, NULL, 0, NULL, 0, info, &outCnt, NULL, NULL);
    fprintf(stdout, "gputest: info kr=0x%x gpu_id=0x%llx mhz=%llu armed=%llu irqs=%llu comp=%llu g1_jobs=%llu\n",
            kr, (unsigned long long)info[0], (unsigned long long)info[1],
            (unsigned long long)info[2], (unsigned long long)info[3],
            (unsigned long long)info[4], (unsigned long long)info[5]);
    if (draw_rects) {
        struct {
            struct DFGpuSubmitHeader hdr;
            struct DFGpuCmd cmds[4];
        } batch;
        memset(&batch, 0, sizeof(batch));
        batch.hdr.magic = 0x44464731U;
        batch.hdr.target_sid = 0; /* direct to physical LCD FB */
        batch.hdr.cmd_count = 4;
        batch.cmds[0] = (struct DFGpuCmd){ 1,  80, 120, 220, 80, 0xFFFF3B30U, 0 };
        batch.cmds[1] = (struct DFGpuCmd){ 1, 310, 120, 220, 80, 0xFF34C759U, 0 };
        batch.cmds[2] = (struct DFGpuCmd){ 1, 540, 120, 220, 80, 0xFF007AFFU, 0 };
        batch.cmds[3] = (struct DFGpuCmd){ 1, 770, 120, 220, 80, 0xFFFFCC00U, 0 };
        uint64_t res[2] = {0};
        uint32_t rcnt = 2;
        uint64_t t0 = mach_absolute_time();
        kr = pCall(conn, 0x103, NULL, 0, &batch, sizeof(batch), res, &rcnt, NULL, NULL);
        uint64_t t1 = mach_absolute_time();
        mach_timebase_info_data_t tb = {1, 1};
        mach_timebase_info(&tb);
        uint64_t us = ((t1 - t0) * tb.numer / tb.denom) / 1000ULL;
        fprintf(stdout, "gputest: G1 submit 4 rects -> kr=0x%x done=%llu rc=%lld in %llu us\n",
                kr, (unsigned long long)res[0], (long long)res[1], (unsigned long long)us);
        outCnt = 6;
        if (pCall(conn, 0x100, NULL, 0, NULL, 0, info, &outCnt, NULL, NULL) == KERN_SUCCESS) {
            fprintf(stdout, "gputest: post mhz=%llu irqs=%llu comp=%llu g1_jobs=%llu\n",
                    (unsigned long long)info[1], (unsigned long long)info[3],
                    (unsigned long long)info[4], (unsigned long long)info[5]);
        }
    }
    pClose(conn);
    fflush(stdout);
    return kr == KERN_SUCCESS ? 0 : 4;
}

static int run_batt(void)
{
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!h) { fprintf(stdout, "batt: dlopen IOKit failed\n"); return 1; }
    fn_IOServiceMatching pMatch = (fn_IOServiceMatching)dlsym(h, "IOServiceMatching");
    fn_IOServiceGetMatchingService pGet = (fn_IOServiceGetMatchingService)dlsym(h, "IOServiceGetMatchingService");
    fn_IORegistryEntryCreateCFProperties pProps = (fn_IORegistryEntryCreateCFProperties)dlsym(h, "IORegistryEntryCreateCFProperties");
    fn_IOObjectRelease pRel = (fn_IOObjectRelease)dlsym(h, "IOObjectRelease");
    uint32_t svc = pGet(0, pMatch("IOPMPowerSource"));
    if (!svc) { fprintf(stdout, "batt: IOPMPowerSource not found\n"); return 2; }
    CFMutableDictionaryRef cf = NULL;
    kern_return_t kr = pProps(svc, &cf, kCFAllocatorDefault, 0);
    pRel(svc);
    if (kr != KERN_SUCCESS || !cf) { fprintf(stdout, "batt: props err 0x%x\n", kr); return 3; }
    NSDictionary *d = CFBridgingRelease(cf);
    out([NSString stringWithFormat:@"batt: pct=%@/%@ chg=%@ ext=%@ full=%@ mv=%@ ma=%@ vbus=%@",
            d[@"CurrentCapacity"], d[@"MaxCapacity"], d[@"IsCharging"],
            d[@"ExternalConnected"], d[@"FullyCharged"],
            d[@"Voltage"], d[@"Amperage"], d[@"AdapterVoltage"]]);
    return 0;
}

static void run_battery_bridge_loop(void)
{
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!h) return;
    fn_IOServiceMatching pMatch = (fn_IOServiceMatching)dlsym(h, "IOServiceMatching");
    fn_IOServiceGetMatchingService pGet = (fn_IOServiceGetMatchingService)dlsym(h, "IOServiceGetMatchingService");
    fn_IORegistryEntryCreateCFProperties pProps = (fn_IORegistryEntryCreateCFProperties)dlsym(h, "IORegistryEntryCreateCFProperties");
    fn_IOObjectRelease pRel = (fn_IOObjectRelease)dlsym(h, "IOObjectRelease");
    if (!pMatch || !pGet || !pProps || !pRel) return;

    int tok_tr = 0, tok_pct = 0, tok_plug = 0;
    notify_register_check("com.apple.system.powersources.timeremaining", &tok_tr);
    notify_register_check("com.apple.system.powersources.percent", &tok_pct);
    notify_register_check("com.apple.springboard.pluggedin", &tok_plug);

    int last_pct = -1, last_chg = -1, last_ext = -1, last_full = -1;
    int ticks = 0;
    for (;;) {
        @autoreleasepool {
            uint32_t svc = pGet(0, pMatch("IOPMPowerSource"));
            if (svc) {
                CFMutableDictionaryRef cf = NULL;
                kern_return_t kr = pProps(svc, &cf, kCFAllocatorDefault, 0);
                pRel(svc);
                if (kr == KERN_SUCCESS && cf) {
                    NSDictionary *d = CFBridgingRelease(cf);
                    int pct  = [d[@"CurrentCapacity"] intValue];
                    int chg  = [d[@"IsCharging"] boolValue] ? 1 : 0;
                    int ext  = [d[@"ExternalConnected"] boolValue] ? 1 : 0;
                    int full = [d[@"FullyCharged"] boolValue] ? 1 : 0;
                    if (pct < 1) pct = 1;
                    if (pct > 100) pct = 100;
                    int dp = (last_pct < 0) ? 100 : abs(pct - last_pct);
                    // Republish on first 4 ticks, any charging/plug state change, or >=2% battery delta
                    if (ticks < 4 || dp >= 2 || chg != last_chg || ext != last_ext || full != last_full) {
                        uint64_t tr_state = ((uint64_t)(pct & 0x7f) << 56) |
                                            (chg ? (1ULL << 22) : 0ULL) |
                                            (full ? (1ULL << 23) : 0ULL) |
                                            (ext ? (1ULL << 24) : 0ULL) |
                                            0x3fffffULL;
                        notify_set_state(tok_tr, tr_state);
                        notify_set_state(tok_pct, (uint64_t)pct);
                        notify_set_state(tok_plug, (uint64_t)(ext ? 1 : 0));
                        notify_post("com.apple.system.powersources.timeremaining");
                        notify_post("com.apple.system.powersources.percent");
                        notify_post("com.apple.system.powersources.source");
                        if (ext != last_ext) {
                            notify_post("com.apple.springboard.pluggedin");
                        }
                        if (ticks == 0 || dp >= 2 || chg != last_chg || ext != last_ext) {
                            out([NSString stringWithFormat:@"battbridge: pct=%d%% chg=%d ext=%d full=%d", pct, chg, ext, full]);
                        }
                        last_pct = pct; last_chg = chg; last_ext = ext; last_full = full;
                    }
                }
            }
        }
        ticks++;
        sleep(ticks < 10 ? 5 : 4);
    }
}

static int run_boot_all(void)
{
    run_seed();
    // Wait briefly for lsd to become available, then verify all 50 apps are present
    for (int tries = 0; tries < 25; tries++) {
        @autoreleasepool {
            LSApplicationWorkspace *ws = [LSApplicationWorkspace defaultWorkspace];
            if (ws) {
                NSArray *apps = [ws respondsToSelector:@selector(allInstalledApplications)] ?
                    [ws allInstalledApplications] : [ws allApplications];
                if (apps.count >= 45) {
                    out([NSString stringWithFormat:@"dfuicache: boot fast-path ok (%lu apps already in LS)",
                         (unsigned long)apps.count]);
                    break;
                }
                if (tries >= 3) {
                    out([NSString stringWithFormat:@"dfuicache: LS has %lu apps (<45), registering all apps...",
                         (unsigned long)apps.count]);
                    run_register(NO);
                    break;
                }
            }
        }
        sleep(2);
    }
    // Stay resident as lightweight (<3 MB) notifyd battery/charging publisher for SpringBoard
    run_battery_bridge_loop();
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc > 1 && !strcmp(argv[1], "seed")) {
            run_seed();
            return 0;
        }
        if (argc > 1 && !strcmp(argv[1], "battbridge")) {
            run_battery_bridge_loop();
            return 0;
        }
        if (argc > 1 && !strcmp(argv[1], "gputest")) {
            int draw = (argc > 2 && !strcmp(argv[2], "info")) ? 0 : 1;
            return run_gputest(draw);
        }
        if (argc > 1 && !strcmp(argv[1], "gputest2")) {
            int n = (argc > 2) ? atoi(argv[2]) : 100;
            return run_gputest2(n);
        }
        if (argc > 1 && !strcmp(argv[1], "batt")) {
            return run_batt();
        }
        if (argc > 2 && !strcmp(argv[1], "z64")) {
            int s = (argc > 3) ? atoi(argv[3]) : 0;
            int e = (argc > 4) ? atoi(argv[4]) : -1;
            return run_z64(argv[2], s, e);
        }
        if (argc > 2 && !strcmp(argv[1], "sample")) {
            int iters = (argc > 3) ? atoi(argv[3]) : 5;
            return run_sample((pid_t)atoi(argv[2]), iters);
        }
        if (argc > 1 && !strcmp(argv[1], "boot")) {
            return run_boot_all();
        }
        if (argc > 1 && !strcmp(argv[1], "list")) {
            LSApplicationWorkspace *ws = [LSApplicationWorkspace defaultWorkspace];
            NSArray *apps = [ws respondsToSelector:@selector(allInstalledApplications)] ?
                [ws allInstalledApplications] : [ws allApplications];
            out([NSString stringWithFormat:@"dfuicache: %lu apps in LS:", (unsigned long)apps.count]);
            for (LSApplicationProxy *app in apps) {
                NSString *bid = [app respondsToSelector:@selector(applicationIdentifier)] ?
                    [app applicationIdentifier] : [app description];
                out([NSString stringWithFormat:@"  %@", bid]);
            }
            return 0;
        }
        if (argc > 2 && !strcmp(argv[1], "launch")) {
            LSApplicationWorkspace *ws = [LSApplicationWorkspace defaultWorkspace];
            NSString *bid = [NSString stringWithUTF8String:argv[2]];
            BOOL ok = [ws openApplicationWithBundleID:bid];
            out([NSString stringWithFormat:@"dfuicache: launch %@ -> %d", bid, ok]);
            return ok ? 0 : 1;
        }
        BOOL rebuild = (argc > 1 && !strcmp(argv[1], "rebuild"));
        return run_register(rebuild);
    }
}
