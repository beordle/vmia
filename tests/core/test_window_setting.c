// The guest window setting every worker takes (core/instance/window_setting.h): --debug window and
// --debug window-fork, their defaults, bounds and refusals.

#include "check.h"
#include "core/instance/window_setting.h"

#include <stddef.h>
#include <string.h>

static const uint64_t GIB = UINT64_C(1) << 30;

static void test_kinds(void) {
    WindowSetting setting;
    CHECK(window_setting_parse(NULL, NULL, &setting) == NULL);
    CHECK_EQ(setting.kind, WINDOW_SETTING_NONE);
    CHECK_EQ(setting.fork_host, 0);

    CHECK(window_setting_parse("linear", NULL, &setting) == NULL);
    CHECK_EQ(setting.kind, WINDOW_SETTING_LINEAR);
    CHECK_EQ(setting.bytes, 64 * GIB);
    CHECK(window_setting_parse("linear:4", NULL, &setting) == NULL); // AArch64's 4 GiB mode
    CHECK_EQ(setting.bytes, 4 * GIB);

    CHECK(window_setting_parse("chunked", NULL, &setting) == NULL);
    CHECK_EQ(setting.kind, WINDOW_SETTING_CHUNKED);
    CHECK_EQ(setting.bytes, 64 * GIB);
    CHECK_EQ(setting.shift, 30);
    CHECK(window_setting_parse("chunked:2", NULL, &setting) == NULL);
    CHECK_EQ(setting.bytes, 2 * GIB);
    CHECK_EQ(setting.shift, 30);
    CHECK(window_setting_parse("chunked:2:24", NULL, &setting) == NULL);
    CHECK_EQ(setting.bytes, 2 * GIB);
    CHECK_EQ(setting.shift, 24);
}

static void test_refused(void) {
    static const char *const wrong[] = {
        "", "1", "0", "linearly", "linear:", "linear:6", "linear:0", "linear:65540", "linear:8:30", "chunked:",
        "chunked:0", "chunked:65537", "chunked:2:20", "chunked:2:41", "chunked:2:24:1", "chunked:-1", "chunked:+2",
        "chunked:99999999999999999999", "chunked 2",
    };
    for (size_t index = 0; index < sizeof(wrong) / sizeof(wrong[0]); ++index) {
        WindowSetting setting;
        CHECK(window_setting_parse(wrong[index], NULL, &setting) != NULL);
        CHECK_EQ(setting.kind, WINDOW_SETTING_NONE);
    }
}

static void test_fork(void) {
    WindowSetting setting;
    CHECK(window_setting_parse("chunked", "host", &setting) == NULL);
    CHECK_EQ(setting.fork_host, 1);
    CHECK(window_setting_parse("chunked", "inprocess", &setting) == NULL);
    CHECK_EQ(setting.fork_host, 0);
    CHECK(window_setting_parse("chunked", "guest", &setting) != NULL);
    CHECK(window_setting_parse(NULL, "", &setting) != NULL);
}

static void test_debug_switches(void) {
    static const DebugOptionInfo *const tables[] = {window_debug_options, NULL};
    const char *const settings[] = {"window=linear:8", "window-fork=host"};
    CHECK(debug_options_set(settings, 2, tables) == NULL);
    WindowSetting setting;
    CHECK(window_setting_from_debug(&setting) == NULL);
    CHECK_EQ(setting.kind, WINDOW_SETTING_LINEAR);
    CHECK_EQ(setting.bytes, 8 * GIB);
    CHECK_EQ(setting.fork_host, 1);
    const char *const bare[] = {"window"}; // the switch takes a value
    CHECK(debug_options_set(bare, 1, tables) != NULL);
    CHECK(debug_options_set(NULL, 0, tables) == NULL);
    CHECK(window_setting_from_debug(&setting) == NULL);
    CHECK_EQ(setting.kind, WINDOW_SETTING_NONE);
}

// A worker's command line with its switches in front (debug_options_take).
static void test_command_line(void) {
    static const DebugOptionInfo *const tables[] = {window_debug_options, NULL};
    char name[] = "worker", first[] = "--debug=window=chunked", second[] = "--debug=window-fork=host",
         program[] = "/bin/sh", flag[] = "--debug=window=linear";
    char *args[] = {name, first, second, program, flag, NULL};
    int argc = 5;
    char **argv = args;
    CHECK(debug_options_take(&argc, &argv, tables) == NULL);
    CHECK_EQ(argc, 3);
    CHECK(!strcmp(argv[0], "worker") && !strcmp(argv[1], "/bin/sh") && argv[2] == flag);
    CHECK(!strcmp(debug_option("window"), "chunked") && !strcmp(debug_option("window-fork"), "host"));
    char unknown[] = "--debug=no-such-switch";
    char *refused[] = {name, unknown, program, NULL};
    argc = 3;
    argv = refused;
    CHECK(!strcmp(debug_options_take(&argc, &argv, tables), "no-such-switch"));
    char *none[] = {name, program, NULL};
    argc = 2;
    argv = none;
    CHECK(debug_options_take(&argc, &argv, tables) == NULL && argc == 2 && argv == none);
    CHECK(debug_option("window") == NULL);
}

int main(void) {
    test_kinds();
    test_refused();
    test_fork();
    test_debug_switches();
    test_command_line();
    return check_result();
}
