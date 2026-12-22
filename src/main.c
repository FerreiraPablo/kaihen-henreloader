// SPDX-License-Identifier: MIT
// HenReloader - Switch 2 NRO whose only job is reloading kaiHEN without a
// console restart: [A] replaces HEN+RO from sdmc:/kaihen/bin (the new HEN
// restarts the plugins), [Y] force-restarts the running plugins in place.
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
#define CMD_GET_RELOAD_STATUS        105
#define CMD_CANCEL_RELOAD            106
#define CMD_RELOAD_HEN               107

#define ACTION_FORCE_RESTART         5
#define PLUGIN_ACTION_PHASE_FINISHED 3

#define RELOAD_PHASE_WAITING         1
#define RELOAD_PHASE_FAILED          3
#define RELOAD_PHASE_FINISHED        5

#define MAX_PLUGINS                  32

#ifndef KAIHEN_RESULT_UNKNOWN_COMMAND
#define KAIHEN_RESULT_UNKNOWN_COMMAND 0x1ba0a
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

static Service g_ro;
static Service g_hen;
static PadState g_pad;
static HenStatus g_status;
static bool g_reload_supported;
static Result g_reload_probe_rc;
static long long g_new_hen_size = -1; // -1: missing
static long long g_new_ro_size = -1;
static HenPluginName g_plugins[MAX_PLUGINS];
static u32 g_plugin_count;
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

static void refresh_plugins(void) {
    g_plugin_count = 0;
    g_plugin_list_rc = 0;
    for (u32 i = 0; i < MAX_PLUGINS; i++) {
        HenPluginName name;
        memset(&name, 0, sizeof(name));
        Result rc = serviceDispatchInOut(&g_hen, CMD_GET_RUNNING_PLUGIN_NAME, i, name);
        if (R_FAILED(rc)) {
            g_plugin_list_rc = rc;
            break;
        }
        name.name[sizeof(name.name) - 1] = '\0';
        g_plugins[g_plugin_count++] = name;
    }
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
    printf("\nRunning plugins (%u):\n", g_plugin_count);
    if (g_plugin_list_rc == KAIHEN_RESULT_UNKNOWN_COMMAND) {
        printf("  (unsupported by this HEN, rc=0x%x)\n", (unsigned)g_plugin_list_rc);
    }
    for (u32 i = 0; i < g_plugin_count; i++) {
        printf("  - %s\n", g_plugins[i].name);
    }
    printf("\n--------------------------------------------------\n");
    printf("  [A]  Reload HEN+RO (plugins restarted by new HEN)\n");
    printf("  [Y]  Force-restart all running plugins only\n");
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

static void reload_all_plugins(void) {
    char msg[192];
    HenPluginName names[MAX_PLUGINS];
    u32 count = g_plugin_count;
    memcpy(names, g_plugins, sizeof(HenPluginName) * count);

    if (count == 0) {
        snprintf(msg, sizeof(msg), "No running plugins to reload (list rc=0x%x).",
                 (unsigned)g_plugin_list_rc);
        draw_ui(msg);
        return;
    }

    u32 ok = 0, failed = 0;
    char failed_info[96] = "";
    for (u32 i = 0; i < count; i++) {
        snprintf(msg, sizeof(msg), "Force-restarting plugin %u/%u: %s...",
                 i + 1, count, names[i].name);
        draw_ui(msg);
        LocalPluginActionStatus st;
        Result rc = run_plugin_action_sync(names[i].name, ACTION_FORCE_RESTART, &st);
        if (R_SUCCEEDED(rc)) {
            ok++;
        } else {
            failed++;
            snprintf(failed_info, sizeof(failed_info), " last: %s rc=0x%x stage=%u",
                     names[i].name, (unsigned)rc, st.stage);
        }
    }
    refresh_plugins();
    snprintf(msg, sizeof(msg), "Plugins reloaded: %u OK, %u failed.%s", ok, failed, failed_info);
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
        } else if (down & HidNpadButton_Y) {
            reload_all_plugins();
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
