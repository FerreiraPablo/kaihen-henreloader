// SPDX-License-Identifier: MIT
// HenReloader - Switch 2 NRO whose only job is reloading kaiHEN without a
// console restart: [A] replaces HEN+RO from sdmc:/kaihen/bin (the new HEN
// restarts the plugins); [Up]/[Down] select a running plugin, [Y] gracefully
// restarts it and [B] force-restarts it. Plugins whose toolbox.json marks
// them static ("requires_reboot": true) are shown as [STATIC] and are never
// restarted or ended by this app - they need a console restart.
//
// The installed libkaihen headers predate commands 100-107, so those are
// sent with raw dispatch (same approach as plugin-launcher), against the
// HEN actually running on the console.

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>
#include <kaihen.h>

#define CMD_RUN_PLUGIN_ACTION        100
#define CMD_GET_PLUGIN_ACTION_STATUS 101
#define CMD_GET_RUNNING_PLUGIN_NAME  102
#define CMD_GET_PLUGIN_PROCESS       103
#define CMD_GET_RELOAD_STATUS        105
#define CMD_CANCEL_RELOAD            106
#define CMD_RELOAD_HEN               107

#define ACTION_RESTART               3
#define ACTION_FORCE_RESTART         5
#define PLUGIN_ACTION_PHASE_FINISHED 3
#define PLUGIN_STATE_UNKNOWN         2

#define RELOAD_PHASE_WAITING         1
#define RELOAD_PHASE_FAILED          3
#define RELOAD_PHASE_FINISHED        5

#define MAX_PLUGINS                  32

#ifndef KAIHEN_RESULT_UNKNOWN_COMMAND
#define KAIHEN_RESULT_UNKNOWN_COMMAND 0x1ba0a
#endif
#ifndef KAIHEN_RESULT_PLUGIN_STILL_RUNNING
#define KAIHEN_RESULT_PLUGIN_STILL_RUNNING 0xd5c
#endif

#define NEW_HEN_PATH                 "sdmc:/kaihen/bin/hen/main"
#define NEW_RO_PATH                  "sdmc:/kaihen/bin/ro/main"
#define RELOAD_REPORT_PATH           "sdmc:/kaihen/hen-reload.txt"

// HenReloadStatus from kaihen/protocol.h (upstream).
typedef struct {
    u32 phase;
    u32 stage;
    Result result;
    u32 reload_count;
    u32 plugins_started;
    u32 plugins_failed;
} LocalHenReloadStatus;
_Static_assert(sizeof(LocalHenReloadStatus) == 24, "HenReloadStatus layout");

// HenPluginActionRequest / HenPluginActionStatus from kaihen/protocol.h.
typedef struct {
    HenPluginName name;
    u32 action;
    u32 reserved;
} LocalPluginActionRequest;

typedef struct {
    u32 phase;
    u32 stage;
    Result result;
    u32 outcome;
    u64 process_id;
} LocalPluginActionStatus;
_Static_assert(sizeof(LocalPluginActionStatus) == 24, "HenPluginActionStatus layout");

// HenPluginProcess from kaihen/protocol.h (command 103).
typedef struct {
    u64 process_id;
    u32 state; // HenPluginState: 0 stopped, 1 running, 2 unknown, 3 closing
    u32 reserved;
} LocalHenPluginProcess;
_Static_assert(sizeof(LocalHenPluginProcess) == 16, "HenPluginProcess layout");

typedef struct {
    HenPluginName name;
    bool is_static;   // toolbox.json has "requires_reboot": true
    bool state_known; // command 103 answered
    u32 state;
    u64 process_id;
} PluginInfo;

static Service g_ro;
static Service g_hen;
static PadState g_pad;
static HenStatus g_status;
static bool g_reload_supported;
static Result g_reload_probe_rc;
static long long g_new_hen_size = -1; // -1: missing
static long long g_new_ro_size = -1;
static PluginInfo g_plugins[MAX_PLUGINS];
static u32 g_plugin_count;
static u32 g_selected;
static Result g_plugin_list_rc;
static LocalHenReloadStatus g_last_reload;
static bool g_have_reload;

static const char* phase_name(u32 phase) {
    switch (phase) {
        case 0: return "None";
        case 1: return "Waiting";
        case 2: return "Running";
        case 3: return "Failed";
        case 4: return "Plugins";
        case 5: return "Finished";
        default: return "?";
    }
}

static const char* stage_name(u32 stage) {
    switch (stage) {
        case 0: return "None";
        case 1: return "CheckRo";
        case 2: return "StartProcess";
        case 3: return "HandOver";
        case 4: return "CheckIdle";
        case 5: return "LayeredFs";
        case 6: return "Plugins";
        case 7: return "SwitchRo";
        case 8: return "Finish";
        case 9: return "ReplaceRo";
        default: return "?";
    }
}

static Result get_reload_status(Service* hen, LocalHenReloadStatus* out) {
    memset(out, 0, sizeof(*out));
    return serviceDispatchOut(hen, CMD_GET_RELOAD_STATUS, *out);
}

static void refresh_files(void) {
    struct stat st;
    g_new_hen_size = (stat(NEW_HEN_PATH, &st) == 0) ? (long long)st.st_size : -1;
    g_new_ro_size = (stat(NEW_RO_PATH, &st) == 0) ? (long long)st.st_size : -1;
}

// --- toolbox.json "requires_reboot" (static) detection -------------------
// Mirrors upstream kaiHEN's parser: a missing file, a file over 1 KiB, or a
// malformed file all mean the defaults ("requires_reboot": false). Only a
// bare `true` for the exact key "requires_reboot" in a valid single JSON
// object marks the plugin static.
typedef struct {
    const char* at;
    const char* end;
} ToolboxCursor;

static void tb_skip_space(ToolboxCursor* c) {
    while (c->at < c->end &&
           (*c->at == ' ' || *c->at == '\t' || *c->at == '\n' || *c->at == '\r'))
        c->at++;
}

static bool tb_take(ToolboxCursor* c, char ch) {
    tb_skip_space(c);
    if (c->at == c->end || *c->at != ch) return false;
    c->at++;
    return true;
}

static bool tb_read_string(ToolboxCursor* c, const char** out, size_t* len) {
    if (!tb_take(c, '"')) return false;
    const char* start = c->at;
    while (c->at < c->end) {
        const char ch = *c->at;
        if (ch == '"') {
            *out = start;
            *len = (size_t)(c->at - start);
            c->at++;
            return true;
        }
        if ((unsigned char)ch < 0x20) return false;
        if (ch == '\\' && c->end - c->at < 2) return false;
        c->at += ch == '\\' ? 2 : 1;
    }
    return false;
}

static bool tb_read_word(ToolboxCursor* c, const char** out, size_t* len) {
    tb_skip_space(c);
    const char* start = c->at;
    while (c->at < c->end &&
           ((*c->at >= '0' && *c->at <= '9') || (*c->at >= 'a' && *c->at <= 'z') ||
            (*c->at >= 'A' && *c->at <= 'Z') || *c->at == '+' || *c->at == '-' || *c->at == '.'))
        c->at++;
    *out = start;
    *len = (size_t)(c->at - start);
    return *len != 0;
}

static bool tb_skip_nested(ToolboxCursor* c) {
    u32 depth = 0;
    while (c->at < c->end) {
        const char* text;
        size_t len;
        if (*c->at == '"') {
            if (!tb_read_string(c, &text, &len)) return false;
            continue;
        }
        const char ch = *c->at++;
        if (ch == '{' || ch == '[') {
            depth++;
        } else if (ch == '}' || ch == ']') {
            if (depth == 0) return false;
            if (--depth == 0) return true;
        }
    }
    return false;
}

static bool tb_same(const char* text, size_t len, const char* expected) {
    return strlen(expected) == len && memcmp(text, expected, len) == 0;
}

static bool parse_toolbox_requires_reboot(const char* text, size_t size) {
    bool read = false;
    ToolboxCursor c = {text, text + size};
    if (size >= 3 && memcmp(text, "\xEF\xBB\xBF", 3) == 0) c.at += 3; // UTF-8 BOM
    if (!tb_take(&c, '{')) return false;
    if (!tb_take(&c, '}')) {
        for (;;) {
            const char* key;
            size_t key_len;
            if (!tb_read_string(&c, &key, &key_len) || !tb_take(&c, ':')) return false;
            tb_skip_space(&c);
            if (c.at == c.end) return false;
            if (*c.at == '"') {
                const char* value;
                size_t len;
                if (!tb_read_string(&c, &value, &len)) return false;
            } else if (*c.at == '{' || *c.at == '[') {
                if (!tb_skip_nested(&c)) return false;
            } else {
                const char* word;
                size_t len;
                if (!tb_read_word(&c, &word, &len)) return false;
                if (tb_same(key, key_len, "requires_reboot")) {
                    if (tb_same(word, len, "true")) read = true;
                    else if (tb_same(word, len, "false")) read = false;
                }
            }
            if (tb_take(&c, '}')) break;
            if (!tb_take(&c, ',')) return false;
        }
    }
    tb_skip_space(&c);
    return c.at == c.end && read;
}

static bool plugin_is_static(const char* name) {
    // Names come from HEN's folder listing; reject anything path-like.
    if (!name[0] || strchr(name, '/') || strstr(name, "..")) return true;
    char path[160];
    int n = snprintf(path, sizeof(path), "sdmc:/kaihen/plugins/%s/toolbox.json", name);
    if (n < 0 || (size_t)n >= sizeof(path)) return true; // cannot validate: treat as static
    FILE* f = fopen(path, "rb");
    if (!f) return false; // no toolbox.json: upstream default is not static
    char buf[1026];
    size_t len = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (len > 1024) return false; // upstream: over 1 KiB uses all defaults
    return parse_toolbox_requires_reboot(buf, len);
}

static void refresh_one_plugin(PluginInfo* p) {
    p->is_static = plugin_is_static(p->name.name);
    LocalHenPluginProcess proc;
    memset(&proc, 0, sizeof(proc));
    Result rc = serviceDispatchInOut(&g_hen, CMD_GET_PLUGIN_PROCESS, p->name, proc);
    if (R_SUCCEEDED(rc)) {
        p->state_known = true;
        p->state = proc.state;
        p->process_id = proc.process_id;
    } else {
        p->state_known = false;
        p->state = PLUGIN_STATE_UNKNOWN; // conservative: block restart actions
        p->process_id = 0;
    }
}

static bool same_plugin_name(const char* a, const char* b) {
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

static void refresh_plugins(void) {
    g_plugin_count = 0;
    g_plugin_list_rc = 0;
    for (u32 i = 0; i < MAX_PLUGINS; i++) {
        PluginInfo info;
        memset(&info, 0, sizeof(info));
        Result rc = serviceDispatchInOut(&g_hen, CMD_GET_RUNNING_PLUGIN_NAME, i, info.name);
        if (R_FAILED(rc)) {
            g_plugin_list_rc = rc;
            break;
        }
        info.name.name[sizeof(info.name.name) - 1] = '\0';
        refresh_one_plugin(&info);
        g_plugins[g_plugin_count++] = info;
    }
    if (g_plugin_count == 0) g_selected = 0;
    else if (g_selected >= g_plugin_count) g_selected = g_plugin_count - 1;
}

static void refresh_reload_status(void) {
    LocalHenReloadStatus st;
    Result rc = get_reload_status(&g_hen, &st);
    g_reload_supported = R_SUCCEEDED(rc);
    g_reload_probe_rc = rc;
    if (g_reload_supported) {
        g_last_reload = st;
        g_have_reload = true;
    }
}

static void draw_ui(const char* msg) {
    consoleClear();
    printf("==================================================\n");
    printf("       HenReloader - kaiHEN reload (no restart)\n");
    printf("==================================================\n\n");
    printf("HEN PID           : %llu (protocol %u)\n",
           (unsigned long long)g_status.process_id, g_status.protocol_version);
    printf("HEN reload (105)  : %s", g_reload_supported ? "supported" : "NOT supported");
    if (!g_reload_supported) printf(" (rc=0x%x)", (unsigned)g_reload_probe_rc);
    printf("\n");
    printf("New HEN on SD     : %s%s\n", NEW_HEN_PATH,
           g_new_hen_size >= 0 ? "present" : "MISSING");
    printf("New RO on SD      : %s%s\n", NEW_RO_PATH,
           g_new_ro_size >= 0 ? "present" : "MISSING");
    if (g_have_reload) {
        printf("\nLast reload       : phase=%s stage=%s result=0x%x\n",
               phase_name(g_last_reload.phase), stage_name(g_last_reload.stage),
               (unsigned)g_last_reload.result);
        printf("                    reloads=%u plugins started=%u failed=%u\n",
               g_last_reload.reload_count, g_last_reload.plugins_started,
               g_last_reload.plugins_failed);
    }
    printf("\nRunning plugins (%u) - [Up]/[Down] select:\n", g_plugin_count);
    if (g_plugin_list_rc == KAIHEN_RESULT_UNKNOWN_COMMAND) {
        printf("  (unsupported by this HEN, rc=0x%x)\n", (unsigned)g_plugin_list_rc);
    }
    for (u32 i = 0; i < g_plugin_count; i++) {
        const PluginInfo* p = &g_plugins[i];
        printf("  %c %s", i == g_selected ? '>' : '-', p->name.name);
        if (p->is_static) {
            printf("  \x1b[31m[STATIC]\x1b[0m");
        } else if (p->state_known && p->state == PLUGIN_STATE_UNKNOWN) {
            printf("  [UNKNOWN]");
        } else if (p->state_known && p->state == 3) {
            printf("  [CLOSING]");
        }
        printf("\n");
    }
    printf("\n--------------------------------------------------\n");
    printf("  [A]  Reload HEN+RO (plugins restarted by new HEN)\n");
    printf("  [Y]  Graceful-restart selected plugin\n");
    printf("  [B]  Force-restart selected plugin\n");
    // Only advertised while GetReloadStatus reports a waiting reload.
    if (g_have_reload && g_last_reload.phase == RELOAD_PHASE_WAITING) {
        printf("  [X]  Cancel a waiting reload\n");
    }
    printf("  [+]  Exit to hbmenu\n");
    printf("--------------------------------------------------\n\n");
    if (msg && msg[0]) printf("  %s\n", msg);
    consoleUpdate(NULL);
}

static Result run_plugin_action_sync(const char* name, u32 action, LocalPluginActionStatus* out_st) {
    LocalPluginActionRequest req;
    memset(&req, 0, sizeof(req));
    memset(out_st, 0, sizeof(*out_st));
    strncpy(req.name.name, name, sizeof(req.name.name) - 1);
    req.action = action;

    Result rc = serviceDispatchIn(&g_hen, CMD_RUN_PLUGIN_ACTION, req);
    if (R_FAILED(rc)) return rc;

    for (int i = 0; i < 300; i++) { // up to ~30 s
        memset(out_st, 0, sizeof(*out_st));
        rc = serviceDispatchOut(&g_hen, CMD_GET_PLUGIN_ACTION_STATUS, *out_st);
        if (R_FAILED(rc)) return rc;
        if (out_st->phase == PLUGIN_ACTION_PHASE_FINISHED) return out_st->result;
        svcSleepThread(100000000ULL);
    }
    return MAKERESULT(Module_Libnx, LibnxError_Timeout);
}

// Restarts the selected plugin individually. STATIC plugins (toolbox.json
// "requires_reboot": true) and plugins whose process HEN cannot identify
// are blocked: ending them safely needs a console restart. The toolbox and
// process state are re-validated immediately before acting.
static void restart_selected_plugin(u32 action) {
    char msg[256];
    if (g_plugin_count == 0) {
        snprintf(msg, sizeof(msg), "No running plugins to restart (list rc=0x%x).",
                 (unsigned)g_plugin_list_rc);
        draw_ui(msg);
        return;
    }
    if (g_selected >= g_plugin_count) g_selected = g_plugin_count - 1;

    PluginInfo* p = &g_plugins[g_selected];
    char name[sizeof(p->name.name)];
    snprintf(name, sizeof(name), "%s", p->name.name);

    refresh_one_plugin(p); // re-validate right before acting
    if (p->is_static) {
        snprintf(msg, sizeof(msg),
                 "%s is STATIC (toolbox.json requires_reboot) - restart blocked. Reboot the console instead.",
                 name);
        draw_ui(msg);
        return;
    }
    if (!p->state_known || p->state == PLUGIN_STATE_UNKNOWN) {
        snprintf(msg, sizeof(msg),
                 "%s: process state unknown - cannot be stopped/restarted until the console restarts (blocked).",
                 name);
        draw_ui(msg);
        return;
    }

    const char* verb = action == ACTION_FORCE_RESTART ? "Force-restarting" : "Gracefully restarting";
    snprintf(msg, sizeof(msg), "%s selected plugin %s...", verb, name);
    draw_ui(msg);

    LocalPluginActionStatus st;
    Result rc = run_plugin_action_sync(name, action, &st);

    refresh_plugins();
    for (u32 i = 0; i < g_plugin_count; i++) {
        if (same_plugin_name(name, g_plugins[i].name.name)) {
            g_selected = i;
            break;
        }
    }

    if (R_SUCCEEDED(rc)) {
        snprintf(msg, sizeof(msg), "%s restarted OK (new PID %llu).",
                 name, (unsigned long long)st.process_id);
    } else if (rc == KAIHEN_RESULT_PLUGIN_STILL_RUNNING) {
        snprintf(msg, sizeof(msg),
                 "%s still running after the exit request - press [Y] to wait again or [B] to force (rc=0x%x stage=%u).",
                 name, (unsigned)rc, st.stage);
    } else {
        snprintf(msg, sizeof(msg), "%s restart failed: rc=0x%x (stage=%u).",
                 name, (unsigned)rc, st.stage);
    }
    draw_ui(msg);
}

// There is no way back to the loader/hbmenu after a reload (its sessions
// belonged to the old HEN), and exiting via [A]/[+] into the loader crashes
// for the same reason. So tell the user to leave via the HOME button to the
// HOME Menu and restart hbmenu from there, and wait here until the system
// ends this app (applet exit request); never exit on a button press.
static void show_close_and_reopen_hbmenu(void) {
    consoleClear();
    printf("==================================================\n");
    printf("       HenReloader - HEN reload done\n");
    printf("==================================================\n\n");
    printf("  Press the HOME button to go to the HOME Menu,\n");
    printf("  then restart the homebrew menu\n");
    printf("  (launch a game holding R).\n\n");
    printf("  Do not press [A] or [+] to exit - that crashes.\n");
    consoleUpdate(NULL);
    while (appletMainLoop()) {
        svcSleepThread(100000000ULL);
    }
}

// Returns 0 = failed, old HEN still in charge (safe to keep using sessions);
// 1 = old HEN exited (reload handed over; caller exits this app), or
// 3 = applet exit was requested while waiting.
static int reload_hen(void) {
    char msg[224];
    refresh_files();
    if (g_new_hen_size < 0 || g_new_ro_size < 0) {
        snprintf(msg, sizeof(msg), "Copy the new kaihen/bin/hen/main and kaihen/bin/ro/main to the SD card first.");
        draw_ui(msg);
        return 0;
    }

    // A HEN reload ends and restarts every plugin. Refuse it while a STATIC
    // plugin (toolbox.json requires_reboot) is running: it cannot be ended
    // safely this way and needs a real console restart.
    refresh_plugins();
    for (u32 i = 0; i < g_plugin_count; i++) {
        if (g_plugins[i].is_static) {
            snprintf(msg, sizeof(msg),
                     "STATIC plugin '%s' is running (toolbox.json requires_reboot): a HEN reload would end/restart it - reboot the console instead.",
                     g_plugins[i].name.name);
            draw_ui(msg);
            return 0;
        }
    }

    Handle new_handle = INVALID_HANDLE;
    Result rc = serviceDispatch(&g_hen, CMD_RELOAD_HEN,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &new_handle);
    if (R_FAILED(rc) || new_handle == INVALID_HANDLE) {
        snprintf(msg, sizeof(msg),
                 "ReloadHenFromApplication failed: rc=0x%x%s. Old HEN still running (see %s).",
                 (unsigned)rc,
                 rc == KAIHEN_RESULT_UNKNOWN_COMMAND ? " (this HEN has no reload commands; restart once into a newer kaiHEN)" : "",
                 RELOAD_REPORT_PATH);
        draw_ui(msg);
        return 0;
    }

    // Only poll the old HEN: when its session stops answering it has exited
    // and handed over to the new HEN, which finishes (RO swap + plugins)
    // without this app. No serviceCreate() on the returned session either:
    // that would wait for the not-yet-started new HEN to answer.

    LocalHenReloadStatus st;
    memset(&st, 0, sizeof(st));

    while (appletMainLoop()) {
        padUpdate(&g_pad);
        u64 down = padGetButtonsDown(&g_pad);
        if (down & HidNpadButton_X) {
            serviceDispatch(&g_hen, CMD_CANCEL_RELOAD);
        }

        rc = get_reload_status(&g_hen, &st);
        if (R_FAILED(rc)) { // old HEN has exited
            show_close_and_reopen_hbmenu();
            return 1;
        }

        g_last_reload = st;
        g_have_reload = true;

        if (st.phase == RELOAD_PHASE_FINISHED) {
            show_close_and_reopen_hbmenu();
            return 1;
        }
        if (st.phase == RELOAD_PHASE_FAILED) {
            snprintf(msg, sizeof(msg),
                     "HEN reload failed at stage %s (rc=0x%x). Old HEN still running. See %s.",
                     stage_name(st.stage), (unsigned)st.result, RELOAD_REPORT_PATH);
            if (new_handle != INVALID_HANDLE) svcCloseHandle(new_handle);
            refresh_reload_status();
            refresh_plugins();
            draw_ui(msg);
            return 0;
        }

        snprintf(msg, sizeof(msg), "Reloading HEN: phase=%s stage=%s...",
                 phase_name(st.phase), stage_name(st.stage));
        draw_ui(msg);
        svcSleepThread(100000000ULL);
    }
    return 3; // applet exit requested while waiting
}

static int wait_exit_input_error(void) {
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        if (padGetButtonsDown(&g_pad) & HidNpadButton_Plus) break;
        svcSleepThread(16000000ULL);
    }
    consoleExit(NULL);
    return 1;
}

int main(void) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);

    Result rc = kaihenGetRoSession(&g_ro);
    if (R_SUCCEEDED(rc)) rc = kaihenOpenHomebrewSession(&g_ro, &g_hen);
    if (R_FAILED(rc)) {
        printf("Error opening kaiHEN session: rc=0x%x\nPress + to exit.\n", (unsigned)rc);
        consoleUpdate(NULL);
        return wait_exit_input_error();
    }

    memset(&g_status, 0, sizeof(g_status));
    henGetStatus(&g_hen, &g_status);

    refresh_files();
    refresh_plugins();
    refresh_reload_status();

    char msg[224] = "Ready. Put the new hen/main + ro/main on the SD card before [A].";
    draw_ui(msg);

    while (appletMainLoop()) {
        padUpdate(&g_pad);
        u64 down = padGetButtonsDown(&g_pad);

        if (down & HidNpadButton_Plus) {
            break;
        } else if (down & HidNpadButton_A) {
            int outcome = reload_hen();
            if (outcome != 0) {
                // Reload handed over (user was told to close this app and
                // reopen hbmenu) or exiting: do not go back to the loader.
                return 0;
            }
        } else if (down & HidNpadButton_Up) {
            if (g_selected > 0) g_selected--;
            draw_ui(msg);
        } else if (down & HidNpadButton_Down) {
            if (g_selected + 1 < g_plugin_count) g_selected++;
            draw_ui(msg);
        } else if (down & HidNpadButton_Y) {
            restart_selected_plugin(ACTION_RESTART);
        } else if (down & HidNpadButton_B) {
            restart_selected_plugin(ACTION_FORCE_RESTART);
        } else if (down & HidNpadButton_X) {
            // Fresh status first: only act if a reload is actually waiting.
            refresh_reload_status();
            if (g_have_reload && g_last_reload.phase == RELOAD_PHASE_WAITING) {
                Result crc = serviceDispatch(&g_hen, CMD_CANCEL_RELOAD);
                refresh_reload_status();
                snprintf(msg, sizeof(msg), "CancelReload rc=0x%x.", (unsigned)crc);
                draw_ui(msg);
            }
        }

        svcSleepThread(16000000ULL);
    }

    serviceClose(&g_hen);
    serviceClose(&g_ro);
    consoleExit(NULL);
    return 0;
}
