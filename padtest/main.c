// SPDX-License-Identifier: GPL-3.0-or-later
// padtest: does a virtual controller (hid:dbg, "Hdls") work on a Switch 2?
// It adds one, presses a few buttons on it, and checks that this app sees them.
// Each step is in padtest.log before it runs, so the last line names the step
// that crashed or hung. Follow it with: ssh ... tail -f /switch/padtest/padtest.log
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <malloc.h>
#include <sys/stat.h>
#include <switch.h>

#define DIR_PATH "sdmc:/switch/padtest"

static PadState g_exit, g_pads[8];

static void say(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    printf("%s\n", line);
    consoleUpdate(NULL);
    FILE* f = fopen(DIR_PATH "/padtest.log", "a");
    if (f) { fprintf(f, "%s\n", line); fclose(f); }
}

static bool ok(const char* what, Result rc) {
    if (R_SUCCEEDED(rc)) say("  ok: %s", what);
    else say("  FAILED: %s: 0x%x (2%03d-%04d)", what, rc, R_MODULE(rc), R_DESCRIPTION(rc));
    return R_SUCCEEDED(rc);
}

/* Lists the virtual controllers the system reports. False if the list cannot
   be right, which would mean this system uses another layout. */
static bool dump(HiddbgHdlsSessionId id, const char* when, s32* count) {
    static HiddbgHdlsStateList list;
    say("step: read the controller list (%s)", when);
    memset(&list, 0, sizeof(list));
    if (!ok("hiddbgDumpHdlsStates", hiddbgDumpHdlsStates(id, &list))) return false;
    say("  entries: %d", list.total_entries);
    const u8* raw = (const u8*)&list;
    for (int row = 0; row < 8; row++) {
        char hex[3 * 16 + 1];
        for (int i = 0; i < 16; i++) sprintf(hex + 3 * i, "%02x ", raw[row * 16 + i]);
        say("  %03x: %s", row * 16, hex);
    }
    if (list.total_entries < 0 || list.total_entries > 16) { say("  count makes no sense"); return false; }
    for (int i = 0; i < list.total_entries; i++) {
        const HiddbgHdlsStateListEntry* e = &list.entries[i];
        say("  #%d handle=%lx type=%u interface=%u battery=%u flags=%x buttons=%lx", i, e->handle.handle,
            e->device.deviceType, e->device.npadInterfaceType, e->state.battery_level, e->state.flags, e->state.buttons);
        if (e->state.battery_level > 4 || e->device.npadInterfaceType > 8) { say("  entry makes no sense"); return false; }
    }
    *count = list.total_entries;
    return true;
}

/* Sets the state, waits, and reports which player numbers show the buttons. */
static bool press(HiddbgHdlsHandle h, const char* name, u64 buttons, s32 lx) {
    HiddbgHdlsState st = { .battery_level = 4, .flags = BIT(0), .buttons = buttons, .analog_stick_l = { lx, 0 } };
    say("step: press %s", name);
    if (!ok("hiddbgSetHdlsState", hiddbgSetHdlsState(h, &st))) return false;
    bool seen = false;
    for (int t = 0; t < 30 && !seen; t++) {
        svcSleepThread(16000000);
        for (int p = 0; p < 8; p++) {
            padUpdate(&g_pads[p]);
            HidAnalogStickState l = padGetStickPos(&g_pads[p], 0);
            if (buttons ? (padGetButtons(&g_pads[p]) & buttons) == buttons : l.x > lx / 2) {
                say("  SEEN as player %d after about %d ms", p + 1, (t + 1) * 16);
                seen = true;
            }
        }
    }
    if (!seen) say("  not seen");
    svcSleepThread(150000000);
    st.buttons = 0;
    st.analog_stick_l.x = 0;
    ok("release", hiddbgSetHdlsState(h, &st));
    svcSleepThread(150000000);
    return seen;
}

static void test(void) {
    HiddbgHdlsSessionId id = {0};
    HiddbgHdlsHandle h = {0};
    s32 before = 0, after = 0;

    u32 v = hosversionGet();
    say("padtest 1, system %u.%u.%u", HOSVER_MAJOR(v), HOSVER_MINOR(v), HOSVER_MICRO(v));
    say("step: open hid:dbg (a hang here means homebrew may not use it)");
    if (!ok("hiddbgInitialize", hiddbgInitialize())) return;

    void* work = memalign(0x1000, 0x1000);
    if (!work) { say("out of memory"); hiddbgExit(); return; }
    memset(work, 0, 0x1000);
    say("step: attach the work buffer");
    if (ok("hiddbgAttachHdlsWorkBuffer", hiddbgAttachHdlsWorkBuffer(&id, work, 0x1000))) {
        if (dump(id, "before, read only", &before)) {
            HiddbgHdlsDeviceInfo info = {
                .deviceType = HidDeviceType_FullKey3, .npadInterfaceType = HidNpadInterfaceType_Bluetooth,
                .singleColorBody = RGBA8_MAXALPHA(40, 120, 200), .singleColorButtons = RGBA8_MAXALPHA(255, 255, 255),
                .colorLeftGrip = RGBA8_MAXALPHA(40, 120, 200), .colorRightGrip = RGBA8_MAXALPHA(40, 120, 200),
            };
            say("step: add a virtual Pro Controller");
            if (ok("hiddbgAttachHdlsVirtualDevice", hiddbgAttachHdlsVirtualDevice(&h, &info))) {
                say("  handle=%lx", h.handle);
                svcSleepThread(1500000000);
                if (dump(id, "with ours", &after)) {
                    say("  list went from %d to %d", before, after);
                    int n = 0;
                    n += press(h, "A", HidNpadButton_A, 0);
                    n += press(h, "A again", HidNpadButton_A, 0);
                    n += press(h, "R (opens hbmenu from HOME)", HidNpadButton_R, 0);
                    n += press(h, "D-pad right", HidNpadButton_Right, 0);
                    n += press(h, "left stick right", 0, 0x6000);
                    say("RESULT: %d of 5 inputs seen", n);
                }
                say("step: remove the virtual controller");
                ok("hiddbgDetachHdlsVirtualDevice", hiddbgDetachHdlsVirtualDevice(h));
            }
        } else say("RESULT: stopped before adding a controller");
        say("step: release the work buffer");
        ok("hiddbgReleaseHdlsWorkBuffer", hiddbgReleaseHdlsWorkBuffer(id));
    }
    hiddbgExit();
    free(work);
    say("done");
}

int main(void) {
    consoleInit(NULL);
    mkdir(DIR_PATH, 0777);
    remove(DIR_PATH "/padtest.log");
    padConfigureInput(8, HidNpadStyleSet_NpadStandard);
    padInitializeAny(&g_exit);
    for (int i = 0; i < 8; i++) padInitialize(&g_pads[i], HidNpadIdType_No1 + i);
    svcSleepThread(500000000);

    printf("Do not touch the controller for 10 seconds.\n\n");
    test();
    printf("\nPress + to exit.\n");
    while (appletMainLoop()) {
        padUpdate(&g_exit);
        if (padGetButtonsDown(&g_exit) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
    return 0;
}
