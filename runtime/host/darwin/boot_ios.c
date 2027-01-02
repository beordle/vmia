#include "host/darwin/boot_ios.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define IOS_USER_HOME "/var/mobile"
#define IOS_MEMORY_WARNINGS "/var/run/memory_warning_simulation"

static int dir_exists(const char *path) {
    struct stat st;
    return path && !stat(path, &st) && S_ISDIR(st.st_mode);
}

static int file_exists(const char *path) {
    struct stat st;
    return path && !stat(path, &st) && S_ISREG(st.st_mode);
}

static int mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    return (mkdir(tmp, 0755) && errno != EEXIST) ? -1 : 0;
}

// Find the lexicographically latest iOS Simulator RuntimeRoot under
// /Library/Developer/CoreSimulator/Volumes/iOS_*/.../RuntimeRoot.
static int discover_ios_runtime(char *out_root, size_t out_size,
                                char *out_ver, size_t ver_size,
                                char *out_build, size_t build_size) {
    const char *vols = "/Library/Developer/CoreSimulator/Volumes";
    DIR *d = opendir(vols);
    if (!d) return -1;
    char best_vol[256] = "";
    char best_root[PATH_MAX] = "";
    char best_ver[64] = "26.1";
    char best_build[64] = "23B86";
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "iOS_", 4) != 0) continue;
        char runtimes_dir[PATH_MAX];
        if (snprintf(runtimes_dir, sizeof(runtimes_dir),
                     "%s/%s/Library/Developer/CoreSimulator/Profiles/Runtimes",
                     vols, ent->d_name) >= (int)sizeof(runtimes_dir))
            continue;
        DIR *rd = opendir(runtimes_dir);
        if (!rd) continue;
        struct dirent *rent;
        while ((rent = readdir(rd)) != NULL) {
            if (!strstr(rent->d_name, ".simruntime")) continue;
            char candidate[PATH_MAX];
            char launchd_path[PATH_MAX];
            if (snprintf(candidate, sizeof(candidate), "%s/%s/Contents/Resources/RuntimeRoot",
                         runtimes_dir, rent->d_name) >= (int)sizeof(candidate))
                continue;
            if (snprintf(launchd_path, sizeof(launchd_path), "%s/sbin/launchd_sim",
                         candidate) >= (int)sizeof(launchd_path))
                continue;
            if (!file_exists(launchd_path)) continue;
            if (!best_vol[0] || strcmp(ent->d_name, best_vol) > 0) {
                snprintf(best_vol, sizeof(best_vol), "%s", ent->d_name);
                snprintf(best_root, sizeof(best_root), "%s", candidate);
                snprintf(best_build, sizeof(best_build), "%s", ent->d_name + 4);
                // Extract version from "iOS 26.1.simruntime"
                if (strncmp(rent->d_name, "iOS ", 4) == 0) {
                    const char *dot = strstr(rent->d_name + 4, ".simruntime");
                    if (dot && (size_t)(dot - (rent->d_name + 4)) < sizeof(best_ver)) {
                        size_t vlen = (size_t)(dot - (rent->d_name + 4));
                        memcpy(best_ver, rent->d_name + 4, vlen);
                        best_ver[vlen] = '\0';
                    }
                }
            }
        }
        closedir(rd);
    }
    closedir(d);
    if (!best_root[0]) return -1;
    if (snprintf(out_root, out_size, "%s", best_root) >= (int)out_size) return -1;
    if (out_ver && ver_size) snprintf(out_ver, ver_size, "%s", best_ver);
    if (out_build && build_size) snprintf(out_build, build_size, "%s", best_build);
    return 0;
}

// Find matching dyld_sim_shared_cache_arm64 directory under
// /Library/Developer/CoreSimulator/Caches/dyld/*/*.
static int discover_ios_cache(const char *build_id, char *out_cache, size_t out_size) {
    const char *base = "/Library/Developer/CoreSimulator/Caches/dyld";
    DIR *d = opendir(base);
    if (!d) return -1;
    char best[PATH_MAX] = "";
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char sub[PATH_MAX];
        if (snprintf(sub, sizeof(sub), "%s/%s", base, ent->d_name) >= (int)sizeof(sub)) continue;
        DIR *sd = opendir(sub);
        if (!sd) continue;
        struct dirent *sent;
        while ((sent = readdir(sd)) != NULL) {
            if (!strstr(sent->d_name, "SimRuntime.iOS-")) continue;
            if (build_id && build_id[0] && !strstr(sent->d_name, build_id) && best[0]) continue;
            char cand[PATH_MAX], cache_file[PATH_MAX];
            if (snprintf(cand, sizeof(cand), "%s/%s", sub, sent->d_name) >= (int)sizeof(cand)) continue;
            if (snprintf(cache_file, sizeof(cache_file), "%s/dyld_sim_shared_cache_arm64", cand) >= (int)sizeof(cache_file))
                continue;
            if (!file_exists(cache_file)) continue;
            if (!best[0] || (build_id && build_id[0] && strstr(sent->d_name, build_id))) {
                snprintf(best, sizeof(best), "%s", cand);
            }
        }
        closedir(sd);
    }
    closedir(d);
    if (!best[0]) return -1;
    return snprintf(out_cache, out_size, "%s", best) < (int)out_size ? 0 : -1;
}

static void xml_escape_write(FILE *f, const char *s) {
    for (; s && *s; ++s) {
        switch (*s) {
        case '&': fputs("&amp;", f); break;
        case '<': fputs("&lt;", f); break;
        case '>': fputs("&gt;", f); break;
        default: fputc(*s, f); break;
        }
    }
}

static void write_kv(FILE *f, const char *key, const char *val) {
    if (!val || !val[0]) return;
    fputs("\t\t\t<key>", f);
    xml_escape_write(f, key);
    fputs("</key>\n\t\t\t<string>", f);
    xml_escape_write(f, val);
    fputs("</string>\n", f);
}

static void write_env_dict(FILE *f, const char *runtime_root, const char *cache_dir,
                           const char *data_dir, const char *udid,
                           const char *ios_ver, const char *ios_build,
                           unsigned width, unsigned height,
                           const char *sfb_path, const char *hid_path,
                           const char *caps_path,
                           int emulate_iosurface) {
    char buf[PATH_MAX + 128];
    write_kv(f, "DYLD_ROOT_PATH", runtime_root);
    snprintf(buf, sizeof(buf), "%s/", cache_dir);
    write_kv(f, "DYLD_SHARED_CACHE_DIR", buf);
    write_kv(f, "DYLD_SHARED_REGION", "use");
    if (emulate_iosurface) write_kv(f, "IOSURFACE_REMOTE_EMULATED", "1");
    write_kv(f, "IPHONE_SHARED_RESOURCES_DIRECTORY", data_dir);
    write_kv(f, "IPHONE_SIMULATOR_ROOT", runtime_root);
    write_kv(f, "LS_ENABLE_BUNDLE_LOCALIZATION_CACHING", "1");
    snprintf(buf, sizeof(buf), "%s/usr/bin:%s/bin:%s/usr/sbin:%s/sbin",
             runtime_root, runtime_root, runtime_root, runtime_root);
    write_kv(f, "PATH", buf);
    write_kv(f, "SIMULATOR_ARCHS", "arm64");
    snprintf(buf, sizeof(buf), "%lld", (long long)time(NULL));
    write_kv(f, "SIMULATOR_BOOT_TIME", buf);
    if (caps_path && caps_path[0]) write_kv(f, "SIMULATOR_CAPABILITIES", caps_path);
    write_kv(f, "SIMULATOR_DEVICE_NAME", "iPhone 16 Pro");
    if (sfb_path && sfb_path[0]) write_kv(f, "SIMULATOR_FRAMEBUFFER_FRAMEWORK", sfb_path);
    if (hid_path && hid_path[0]) write_kv(f, "SIMULATOR_HID_SYSTEM_MANAGER", hid_path);
    write_kv(f, "SIMULATOR_HOST_HOME", data_dir);
    write_kv(f, "SIMULATOR_LEGACY_ASSET_SUFFIX", "iphone");
    snprintf(buf, sizeof(buf), "%s/Library/Logs", data_dir);
    write_kv(f, "SIMULATOR_LOG_ROOT", buf);
    snprintf(buf, sizeof(buf), "%u", height);
    write_kv(f, "SIMULATOR_MAINSCREEN_HEIGHT", buf);
    write_kv(f, "SIMULATOR_MAINSCREEN_PITCH", "460.000000");
    write_kv(f, "SIMULATOR_MAINSCREEN_SCALE", "3.000000");
    snprintf(buf, sizeof(buf), "%u", width);
    write_kv(f, "SIMULATOR_MAINSCREEN_WIDTH", buf);
    snprintf(buf, sizeof(buf), "%s" IOS_MEMORY_WARNINGS, data_dir);
    write_kv(f, "SIMULATOR_MEMORY_WARNINGS", buf);
    write_kv(f, "SIMULATOR_MODEL_IDENTIFIER", "iPhone17,1");
    write_kv(f, "SIMULATOR_PRODUCT_CLASS", "D93");
    write_kv(f, "SIMULATOR_ROOT", runtime_root);
    write_kv(f, "SIMULATOR_RUNTIME_BUILD_VERSION", ios_build);
    write_kv(f, "SIMULATOR_RUNTIME_VERSION", ios_ver);
    write_kv(f, "SIMULATOR_SHARED_RESOURCES_DIRECTORY", data_dir);
    write_kv(f, "SIMULATOR_UDID", udid);
    snprintf(buf, sizeof(buf), "%s/tmp/", data_dir);
    write_kv(f, "TMPDIR", buf);
    snprintf(buf, sizeof(buf), "com.apple.CoreSimulator.SimDevice.%s", udid);
    write_kv(f, "XPC_SIMULATOR_LAUNCHD_NAME", buf);
}

// xpcproxy_sim prefixes ProgramArguments[0] with DYLD_ROOT_PATH. Expose the
// companions under that guest root without writing to the installed runtime.
#define IOS_ROOT "/vmia-ios"
// The driver directory must fit in a 63-byte guest mount path.
#define IOS_METAL_ROOT "/ios"
#define IOS_METAL_DRIVER "/System/Library/PrivateFrameworks/MTLSimDriver.framework"
#define IOS_JOBS "/vmia-jobs"
#define IOS_COMPANIONS "/VMIA"

static int write_surface_remote_daemon_plist(const char *plist_path) {
    FILE *f = fopen(plist_path, "wb");
    if (!f) return -1;
    fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
          "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
          "<plist version=\"1.0\">\n"
          "<dict>\n"
          "\t<key>Label</key>\n\t<string>com.vmia.iosurface.remote</string>\n"
          "\t<key>ProgramArguments</key>\n\t<array>\n\t\t<string>", f);
    fputs(IOS_COMPANIONS "/VMIASurfaceRemote</string>\n\t</array>\n"
          "\t<key>MachServices</key>\n\t<dict>\n"
          "\t\t<key>com.apple.IOSurface.Remote</key>\n\t\t<true/>\n"
          "\t</dict>\n"
          "\t<key>RunAtLoad</key>\n\t<true/>\n"
          "\t<key>KeepAlive</key>\n\t<true/>\n"
          "</dict>\n</plist>\n", f);
    return fclose(f) == 0 ? 0 : -1;
}

static int write_capabilities_plist(const char *caps_path, unsigned width, unsigned height) {
    FILE *f = fopen(caps_path, "wb");
    if (!f) return -1;
    fprintf(f,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
            "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n"
            "<dict>\n"
            "\t<key>capabilities</key>\n"
            "\t<dict>\n"
            "\t\t<key>ASTC</key><true/>\n"
            "\t\t<key>ArtworkTraits</key>\n"
            "\t\t<dict>\n"
            "\t\t\t<key>ArtworkDeviceIdiom</key><string>phone</string>\n"
            "\t\t\t<key>ArtworkDeviceProductDescription</key><string>iPhone 16</string>\n"
            "\t\t\t<key>ArtworkDeviceScaleFactor</key><integer>3</integer>\n"
            "\t\t\t<key>ArtworkDeviceSubType</key><integer>%u</integer>\n"
            "\t\t\t<key>ArtworkDisplayGamut</key><string>P3</string>\n"
            "\t\t\t<key>ArtworkDynamicDisplayMode</key><string>0</string>\n"
            "\t\t\t<key>CompatibleDeviceFallback</key><string>iPhone16,1</string>\n"
            "\t\t\t<key>DevicePerformanceMemoryClass</key><integer>8</integer>\n"
            "\t\t\t<key>GraphicsFeatureSetClass</key><string>APPLE9</string>\n"
            "\t\t\t<key>GraphicsFeatureSetFallbacks</key><string>APPLE8:APPLE7:APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0</string>\n"
            "\t\t</dict>\n"
            "\t\t<key>DeviceCornerRadius</key><integer>55</integer>\n"
            "\t\t<key>DeviceSupportsDynamicIsland</key><true/>\n"
            "\t\t<key>GPSCapability</key><true/>\n"
            "\t\t<key>HasThinBezel</key><true/>\n"
            "\t\t<key>HomeButtonType</key><integer>2</integer>\n"
            "\t\t<key>IsLargeFormatPhone</key><true/>\n"
            "\t\t<key>MainScreenClass</key><integer>18</integer>\n"
            "\t\t<key>ScreenDimensionsCapability</key>\n"
            "\t\t<dict>\n"
            "\t\t\t<key>main-screen-class</key><integer>30</integer>\n"
            "\t\t\t<key>main-screen-height</key><integer>%u</integer>\n"
            "\t\t\t<key>main-screen-orientation</key><integer>0</integer>\n"
            "\t\t\t<key>main-screen-pitch</key><integer>460</integer>\n"
            "\t\t\t<key>main-screen-scale</key><integer>3</integer>\n"
            "\t\t\t<key>main-screen-width</key><integer>%u</integer>\n"
            "\t\t</dict>\n"
            "\t\t<key>arm64</key><true/>\n"
            "\t\t<key>cellular-data</key><true/>\n"
            "\t\t<key>contains-cellular-radio</key><true/>\n"
            "\t\t<key>device-name</key><string>iPhone Simulator</string>\n"
            "\t\t<key>displayGamut</key><string>P3</string>\n"
            "\t\t<key>gas-gauge-battery</key><true/>\n"
            "\t\t<key>graphicsFeatureSetClass</key><string>APPLE9</string>\n"
            "\t\t<key>graphicsFeatureSetFallbacks</key><string>APPLE8:APPLE7:APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0</string>\n"
            "\t\t<key>hardware-keyboard</key><true/>\n"
            "\t\t<key>hidpi</key><true/>\n"
            "\t\t<key>homescreen-wallpaper</key><true/>\n"
            "\t\t<key>idiom</key><string>phone</string>\n"
            "\t\t<key>ipad</key><false/>\n"
            "\t\t<key>location-services</key><true/>\n"
            "\t\t<key>marketing-name</key><string>iPhone 16</string>\n"
            "\t\t<key>memoryClass</key><integer>8</integer>\n"
            "\t\t<key>metal</key><true/>\n"
            "\t\t<key>modelIdentifier</key><string>iPhone17,1</string>\n"
            "\t\t<key>multitasking</key><true/>\n"
            "\t\t<key>opengles-1</key><true/>\n"
            "\t\t<key>opengles-2</key><true/>\n"
            "\t\t<key>pearl-id</key><true/>\n"
            "\t\t<key>subtype</key><integer>%u</integer>\n"
            "\t\t<key>touch-id</key><false/>\n"
            "\t\t<key>wifi</key><true/>\n"
            "\t</dict>\n"
            "</dict>\n"
            "</plist>\n",
            height, height, width, height);
    return fclose(f) == 0 ? 0 : -1;
}

static int write_bootstrap_plist(const char *plist_path,
                                 const char *runtime_root, const char *cache_dir,
                                 const char *data_dir, const char *udid,
                                 const char *ios_ver, const char *ios_build,
                                 unsigned width, unsigned height,
                                 const char *sfb_path, const char *hid_path,
                                 const char *caps_path,
                                 int has_surface_remote, int metal) {
    FILE *f = fopen(plist_path, "wb");
    if (!f) return -1;
    int emulate_iosurface = !has_surface_remote;
    char user_home[PATH_MAX];
    snprintf(user_home, sizeof(user_home), "%s" IOS_USER_HOME, data_dir);
    fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
          "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
          "<plist version=\"1.0\">\n"
          "<dict>\n"
          "\t<key>AbortOnUnknownIPC</key>\n\t<false/>\n"
          "\t<key>Bootstrap</key>\n\t<dict>\n"
          "\t\t<key>BinaryOrderPreference</key>\n\t\t<string>arm64</string>\n"
          "\t\t<key>Child</key>\n\t\t<dict>\n", f);
    write_kv(f, "HOME", user_home);
    write_kv(f, "CFFIXED_USER_HOME", user_home);
    if (metal) write_kv(f, "CI_ENABLE_METAL_DAG", "0");
    write_env_dict(f, runtime_root, cache_dir, data_dir, udid, ios_ver, ios_build,
                   width, height, sfb_path, hid_path, caps_path, emulate_iosurface);
    fputs("\t\t</dict>\n\t\t<key>ChildDefaults</key>\n\t\t<dict>\n", f);
    write_kv(f, "HOME", user_home);
    write_kv(f, "CFFIXED_USER_HOME", user_home);
    if (metal) write_kv(f, "CI_ENABLE_METAL_DAG", "0");
    write_env_dict(f, runtime_root, cache_dir, data_dir, udid, ios_ver, ios_build,
                   width, height, sfb_path, hid_path, caps_path, emulate_iosurface);
    fputs("\t\t</dict>\n\t\t<key>Paths</key>\n\t\t<array>\n", f);
    if (has_surface_remote) fputs("\t\t\t<string>" IOS_JOBS "</string>\n", f);
    fputs("\t\t\t<string>", f);
    xml_escape_write(f, runtime_root);
    fputs("/System/Library/LaunchDaemons</string>\n\t\t</array>\n"
          "\t\t<key>Self</key>\n\t\t<dict>\n", f);
    write_env_dict(f, runtime_root, cache_dir, data_dir, udid, ios_ver, ios_build,
                   width, height, sfb_path, hid_path, caps_path, emulate_iosurface);
    fputs("\t\t</dict>\n\t</dict>\n"
          "\t<key>LogServiceLifecycle</key>\n\t<true/>\n"
          "\t<key>LogToConsole</key>\n\t<true/>\n"
          "</dict>\n</plist>\n", f);
    return fclose(f) == 0 ? 0 : -1;
}

static void boot_ios_usage(FILE *out) {
    fputs("usage: vmia boot-ios [OPTIONS]\n"
          "  --name NAME            instance name with --gui for ps/stop (default: ios)\n"
          "  --runtime DIR          iOS Simulator RuntimeRoot (default: auto-detect latest installed)\n"
          "  --cache DIR            dyld_sim_shared_cache_arm64 directory (default: auto-detect)\n"
          "  --data DIR             writable simulator data directory (default: $VMIA_HOME/ios-default)\n"
          "  --size WxH             main display pixel dimensions (default: 1179x2556)\n"
          "  --udid UUID            simulator UDID (default: 00000000-0000-4000-8000-000000000001)\n"
          "  --gui                  open host Cocoa display window via vmia display\n"
          "  --metal                use the experimental VMIA Simulator Metal driver\n"
          "  --unsandboxed          run worker without macOS App Sandbox\n"
          "  --engine auto|shadow   execution engine (default: shadow)\n"
          "  --debug KEY[=VALUE]    forward a debugging switch to vmia run\n", out);
}

int role_boot_ios(int argc, char **argv) {
    const char *name = NULL;
    const char *runtime_arg = NULL;
    const char *cache_arg = NULL;
    const char *data_arg = NULL;
    const char *udid = "00000000-0000-4000-8000-000000000001";
    const char *engine = "shadow";
    const char *debug_opts[16];
    int debug_count = 0;
    unsigned width = 1179, height = 2556;
    int gui = 0, metal = 0;
    int unsandboxed = 0;

    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            boot_ios_usage(stdout);
            return 0;
        } else if (!strcmp(argv[i], "--name") && i + 1 < argc) {
            name = argv[++i];
        } else if (!strcmp(argv[i], "--runtime") && i + 1 < argc) {
            runtime_arg = argv[++i];
        } else if (!strcmp(argv[i], "--cache") && i + 1 < argc) {
            cache_arg = argv[++i];
        } else if (!strcmp(argv[i], "--data") && i + 1 < argc) {
            data_arg = argv[++i];
        } else if (!strcmp(argv[i], "--udid") && i + 1 < argc) {
            udid = argv[++i];
        } else if (!strcmp(argv[i], "--engine") && i + 1 < argc) {
            engine = argv[++i];
        } else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
            unsigned w = 0, h = 0;
            if (sscanf(argv[++i], "%ux%u", &w, &h) != 2 || w < 320 || h < 320 || w > 8192 || h > 8192) {
                fprintf(stderr, "vmia: boot-ios: invalid --size (expected WxH, e.g. 1179x2556)\n");
                return 2;
            }
            width = w;
            height = h;
        } else if (!strcmp(argv[i], "--gui")) {
            gui = 1;
        } else if (!strcmp(argv[i], "--metal")) {
            metal = 1;
        } else if (!strcmp(argv[i], "--unsandboxed")) {
            unsandboxed = 1;
        } else if (!strcmp(argv[i], "--debug") && i + 1 < argc) {
            if (debug_count < 16) debug_opts[debug_count++] = argv[++i];
            else ++i;
        } else {
            fprintf(stderr, "vmia: boot-ios: unexpected argument '%s'\n", argv[i]);
            return 2;
        }
    }

    if (name && !gui) {
        fputs("vmia: boot-ios: --name requires --gui\n", stderr);
        return 2;
    }

    char runtime_root[PATH_MAX] = "";
    char cache_dir[PATH_MAX] = "";
    char ios_ver[64] = "26.1";
    char ios_build[64] = "23B86";

    if (runtime_arg) {
        if (!realpath(runtime_arg, runtime_root)) {
            fprintf(stderr, "vmia: boot-ios: invalid --runtime '%s': %s\n", runtime_arg, strerror(errno));
            return 125;
        }
    } else if (discover_ios_runtime(runtime_root, sizeof(runtime_root), ios_ver, sizeof(ios_ver),
                                    ios_build, sizeof(ios_build))) {
        fprintf(stderr, "vmia: boot-ios: no installed iOS Simulator RuntimeRoot found; pass --runtime DIR\n");
        return 125;
    }

    if (cache_arg) {
        if (!realpath(cache_arg, cache_dir)) {
            fprintf(stderr, "vmia: boot-ios: invalid --cache '%s': %s\n", cache_arg, strerror(errno));
            return 125;
        }
    } else if (discover_ios_cache(ios_build, cache_dir, sizeof(cache_dir))) {
        fprintf(stderr, "vmia: boot-ios: no dyld_sim_shared_cache_arm64 found; pass --cache DIR\n");
        return 125;
    }

    char data_dir[PATH_MAX] = "";
    if (data_arg) {
        if (mkdir_p(data_arg) || !realpath(data_arg, data_dir)) {
            fprintf(stderr, "vmia: boot-ios: cannot prepare --data '%s': %s\n", data_arg, strerror(errno));
            return 125;
        }
    } else {
        const char *vmia_home = getenv("VMIA_HOME");
        const char *home = getenv("HOME");
        if (vmia_home && vmia_home[0]) {
            snprintf(data_dir, sizeof(data_dir), "%s/ios-default", vmia_home);
        } else if (home && home[0]) {
            snprintf(data_dir, sizeof(data_dir), "%s/.vmia/ios-default", home);
        } else {
            snprintf(data_dir, sizeof(data_dir), "/tmp/vmia-ios-default");
        }
        if (mkdir_p(data_dir)) {
            fprintf(stderr, "vmia: boot-ios: cannot create data directory '%s': %s\n", data_dir, strerror(errno));
            return 125;
        }
    }

    const char *subdirs[] = {"tmp", "var/run", "var/run/simulatoraudio", "var/tmp",
                             "Library/Logs", "var/run/vmia-daemons"};
    for (size_t i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); ++i) {
        char p[PATH_MAX];
        if (snprintf(p, sizeof(p), "%s/%s", data_dir, subdirs[i]) < (int)sizeof(p))
            (void)mkdir_p(p);
    }

    // CoreFoundation would otherwise resolve the guest user's cache directory
    // under /var/empty. Keep service homes inside the selected device data.
    char caches[PATH_MAX];
    if (snprintf(caches, sizeof(caches), "%s" IOS_USER_HOME "/Library/Caches", data_dir) >= (int)sizeof(caches) ||
        mkdir_p(caches) || !dir_exists(caches)) {
        fputs("vmia: boot-ios: cannot prepare user caches\n", stderr);
        return 125;
    }

    // Simulator libdispatch opens this vnode with O_EVTONLY when QuartzCore
    // subscribes to memory pressure. Keep the inode and data across boots.
    char warnings_path[PATH_MAX];
    if (snprintf(warnings_path, sizeof(warnings_path), "%s" IOS_MEMORY_WARNINGS, data_dir) >= (int)sizeof(warnings_path)) {
        fputs("vmia: boot-ios: memory warning path too long\n", stderr);
        return 125;
    }
    int warnings_fd = open(warnings_path, O_RDONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0644);
    struct stat warnings_stat;
    if (warnings_fd < 0 || fstat(warnings_fd, &warnings_stat) || !S_ISREG(warnings_stat.st_mode)) {
        if (warnings_fd >= 0) close(warnings_fd);
        fprintf(stderr, "vmia: boot-ios: cannot prepare memory warning file '%s'\n", warnings_path);
        return 125;
    }
    close(warnings_fd);

    // Locate vmia executable and companion VMIASimFramebuffer / VMIASimHID bundles beside it.
    char self_raw[PATH_MAX] = "", self_path[PATH_MAX] = "", self_dir[PATH_MAX] = "";
    uint32_t self_sz = sizeof(self_raw);
    if (_NSGetExecutablePath(self_raw, &self_sz) || !realpath(self_raw, self_path)) {
        fprintf(stderr, "vmia: boot-ios: cannot locate vmia executable\n");
        return 125;
    }
    snprintf(self_dir, sizeof(self_dir), "%s", self_path);
    char *slash = strrchr(self_dir, '/');
    if (slash) *slash = '\0';

    char sfb_path[PATH_MAX] = "", hid_path[PATH_MAX] = "", surface_remote_path[PATH_MAX] = "";
    char cand[PATH_MAX];
    if (snprintf(cand, sizeof(cand), "%s/VMIASimFramebuffer.framework/VMIASimFramebuffer", self_dir) < (int)sizeof(cand) &&
        file_exists(cand)) {
        snprintf(sfb_path, sizeof(sfb_path), "%s", cand);
    }
    if (snprintf(cand, sizeof(cand), "%s/VMIASimHID.bundle", self_dir) < (int)sizeof(cand) &&
        dir_exists(cand)) {
        snprintf(hid_path, sizeof(hid_path), "%s", cand);
    }
    if (snprintf(cand, sizeof(cand), "%s/VMIASurfaceRemote", self_dir) < (int)sizeof(cand) &&
        file_exists(cand)) {
        snprintf(surface_remote_path, sizeof(surface_remote_path), "%s", cand);
    }

    int has_surface_remote = surface_remote_path[0] != 0;
    const char *guest_root = has_surface_remote ? IOS_ROOT : runtime_root;
    char metal_mount[PATH_MAX + 128];
    if (metal) {
        if (!has_surface_remote ||
            snprintf(cand, sizeof(cand), "%s/MTLSimDriver.framework/MTLSimDriver", self_dir) >= (int)sizeof(cand) ||
            !file_exists(cand)) {
            fputs("vmia: boot-ios: --metal requires MTLSimDriver.framework and VMIASurfaceRemote\n", stderr);
            return 125;
        }
        guest_root = IOS_METAL_ROOT;
        snprintf(metal_mount, sizeof(metal_mount), "%s/MTLSimDriver.framework:" IOS_METAL_ROOT IOS_METAL_DRIVER ":ro", self_dir);
    }
    char jobs_mount[PATH_MAX + 64], runtime_mount[PATH_MAX + 64], companion_mount[PATH_MAX + 64];
    if (has_surface_remote) {
        char daemon_plist[PATH_MAX];
        if (snprintf(daemon_plist, sizeof(daemon_plist),
                     "%s/var/run/vmia-daemons/com.vmia.iosurface.remote.plist", data_dir) >= (int)sizeof(daemon_plist) ||
            write_surface_remote_daemon_plist(daemon_plist)) {
            fputs("vmia: boot-ios: cannot write IOSurface service configuration\n", stderr);
            return 125;
        }
        snprintf(jobs_mount, sizeof(jobs_mount), "%s/var/run/vmia-daemons:" IOS_JOBS ":ro", data_dir);
        snprintf(runtime_mount, sizeof(runtime_mount), "%s:%s:ro", runtime_root, guest_root);
        snprintf(companion_mount, sizeof(companion_mount), "%s:%s" IOS_COMPANIONS ":ro", self_dir, guest_root);
    }

    char caps_path[PATH_MAX];
    if (snprintf(caps_path, sizeof(caps_path), "%s/var/run/capabilities.plist", data_dir) >= (int)sizeof(caps_path) ||
        write_capabilities_plist(caps_path, width, height)) {
        fprintf(stderr, "vmia: boot-ios: failed to write %s\n", caps_path);
        return 125;
    }

    char plist_path[PATH_MAX];
    if (snprintf(plist_path, sizeof(plist_path), "%s/var/run/launchd_bootstrap.plist", data_dir) >= (int)sizeof(plist_path) ||
        write_bootstrap_plist(plist_path, guest_root, cache_dir, data_dir, udid,
                              ios_ver, ios_build, width, height, sfb_path, hid_path,
                              caps_path, has_surface_remote, metal)) {
        fprintf(stderr, "vmia: boot-ios: failed to write %s\n", plist_path);
        return 125;
    }

    fprintf(stderr, "vmia: boot-ios runtime=%s (iOS %s %s) screen=%ux%u\n",
            runtime_root, ios_ver, ios_build, width, height);
    if (sfb_path[0]) fprintf(stderr, "vmia: boot-ios framebuffer=%s\n", sfb_path);
    if (hid_path[0]) fprintf(stderr, "vmia: boot-ios hid=%s\n", hid_path);
    if (has_surface_remote) fprintf(stderr, "vmia: boot-ios surface-remote=%s\n", surface_remote_path);

    // Build `vmia run` arguments and exec ourselves so signal handling & engine flags stay unified.
    char env_sim_root[PATH_MAX + 32], env_shared[PATH_MAX + 48], env_log[PATH_MAX + 32];
    char env_udid[128], env_home[PATH_MAX + 16], env_tmp[PATH_MAX + 16];
    char env_launchd_name[160], env_cache[PATH_MAX + 32], env_plist[PATH_MAX + 32];
    snprintf(env_sim_root, sizeof(env_sim_root), "SIMULATOR_ROOT=%s", guest_root);
    snprintf(env_shared, sizeof(env_shared), "SIMULATOR_SHARED_RESOURCES_DIRECTORY=%s", data_dir);
    snprintf(env_log, sizeof(env_log), "SIMULATOR_LOG_ROOT=%s/Library/Logs", data_dir);
    snprintf(env_udid, sizeof(env_udid), "SIMULATOR_UDID=%s", udid);
    snprintf(env_home, sizeof(env_home), "HOME=%s", data_dir);
    snprintf(env_tmp, sizeof(env_tmp), "TMPDIR=%s/tmp", data_dir);
    snprintf(env_launchd_name, sizeof(env_launchd_name),
             "XPC_SIMULATOR_LAUNCHD_NAME=com.apple.CoreSimulator.SimDevice.%s", udid);
    snprintf(env_cache, sizeof(env_cache), "IOS_CACHE=%s", cache_dir);
    snprintf(env_plist, sizeof(env_plist), "IOS_BOOTSTRAP_PLIST=%s", plist_path);

    const char *run_argv[96];
    int n = 0;
    run_argv[n++] = self_path;
    run_argv[n++] = "run";
    if (gui) {
        run_argv[n++] = "--gui=framebuffer";
        run_argv[n++] = "--name";
        run_argv[n++] = name ? name : "ios";
    }
    if (unsandboxed) {
        run_argv[n++] = "--sandbox";
        run_argv[n++] = "none";
    }
    run_argv[n++] = "--engine";
    run_argv[n++] = engine;
    for (int i = 0; i < debug_count; ++i) {
        run_argv[n++] = "--debug";
        run_argv[n++] = debug_opts[i];
    }
    run_argv[n++] = "--root";
    run_argv[n++] = "/";
    if (has_surface_remote) {
        run_argv[n++] = "-v"; run_argv[n++] = jobs_mount;
        run_argv[n++] = "-v"; run_argv[n++] = runtime_mount;
        run_argv[n++] = "-v"; run_argv[n++] = companion_mount;
        if (metal) {
            run_argv[n++] = "-v"; run_argv[n++] = metal_mount;
        }
    }
    run_argv[n++] = "-e"; run_argv[n++] = env_sim_root;
    run_argv[n++] = "-e"; run_argv[n++] = env_shared;
    run_argv[n++] = "-e"; run_argv[n++] = env_log;
    run_argv[n++] = "-e"; run_argv[n++] = env_udid;
    run_argv[n++] = "-e"; run_argv[n++] = env_home;
    run_argv[n++] = "-e"; run_argv[n++] = env_tmp;
    run_argv[n++] = "-e"; run_argv[n++] = env_launchd_name;
    run_argv[n++] = "-e"; run_argv[n++] = env_cache;
    run_argv[n++] = "-e"; run_argv[n++] = env_plist;
    run_argv[n++] = "/bin/sh";
    run_argv[n++] = "-c";
    run_argv[n++] = "/bin/sleep 0.1 & "
                    "export XPC_SIMULATOR_HOLDING_TANK_HACK=$! "
                    "DYLD_ROOT_PATH=\"$SIMULATOR_ROOT\" "
                    "DYLD_SHARED_CACHE_DIR=\"$IOS_CACHE\" "
                    "DYLD_SHARED_REGION=use; "
                    "exec \"$SIMULATOR_ROOT/sbin/launchd_sim\" \"$IOS_BOOTSTRAP_PLIST\"";
    run_argv[n] = NULL;

    execv(self_path, (char *const *)run_argv);
    fprintf(stderr, "vmia: boot-ios: execv(%s) failed: %s\n", self_path, strerror(errno));
    return 125;
}
