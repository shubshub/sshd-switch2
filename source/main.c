// SPDX-License-Identifier: GPL-3.0-or-later
// sshd for Switch 2 (kaiHEN): SFTP and a small built-in shell over SSH, on wolfSSH.
// Public-key login only, from sdmc:/switch/sshd/authorized_keys.
//
// Built twice: sshd.nro, an app for hbmenu, and with -DPLUGIN sshd.nso, a
// kaiHEN plugin that runs in a process of its own for as long as the console is on.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdalign.h>
#include <errno.h>
#include <strings.h>
#include <malloc.h>
#include <unistd.h>
#include <fcntl.h>
#include <reent.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <switch.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/random.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssh/ssh.h>
#include <wolfssh/wolfsftp.h>

#ifdef PLUGIN
#include <kaihen/plugin.h>
/* The plugin shares memory with the running game, so everything has a fixed,
   small size: this heap holds the sockets, the sessions and their stacks. */
u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 0x400000;
u32 __nx_fs_num_sessions = 3;
void __appInit(void) {}
void __appExit(void) {}
#define LOG_NAME     "sshd-plugin.log"
#define STACK_SIZE   0x20000
#define WINDOW_SIZE  (256 * 1024)
#else
#define LOG_NAME     "sshd.log"
#define STACK_SIZE   0x80000
#define WINDOW_SIZE  0     /* DEFAULT_WINDOW_SZ */
#endif

#define PORT         2222  /* the Switch refuses homebrew ports below 1024 */
#define MAX_SESSIONS 4
#define CONF_DIR     "sdmc:/switch/sshd"
#define HOST_KEY     CONF_DIR "/ssh_host_ecdsa_key.der"
#define AUTH_KEYS    CONF_DIR "/authorized_keys"

static volatile bool running = true;
// `launch <nro> [arg]`: hbloader loads it once sshd exits (envSetNextLoad).
static volatile bool g_launch;
static char g_next_path[1024], g_next_argv[2100];
static WOLFSSH_CTX* g_ctx;

/* ---- diagnostics: a step log, crash.txt on a CPU exception ------------- */

/* Opens the log for each line: while a file is open for writing, the Switch
   lets nobody read it, over SSH included. */
static void log_line(const char* fmt, va_list ap) {
    static Mutex lock;
    mutexLock(&lock);
    FILE* f = fopen(CONF_DIR "/" LOG_NAME, "a");
    if (f) {
        fprintf(f, "[%lu] ", (unsigned long)(armTicksToNs(armGetSystemTick()) / 1000000000));
        vfprintf(f, fmt, ap);
        fputc('\n', f);
        fclose(f);
    }
    mutexUnlock(&lock);
}

static void LOG(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_line(fmt, ap);
    va_end(ap);
}

/* For the user: on the app's screen, or in the plugin's log. */
static void say(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
#ifdef PLUGIN
    log_line(fmt, ap);
#else
    vprintf(fmt, ap);
    putchar('\n');
#endif
    va_end(ap);
}

u32 __nx_exception_ignoredebug = 1;
alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
extern char __start__[];

/* Records where it died; `addr2line -e sshd.elf <elf+...>` maps it to source.
   Returning hands the crash back to the system as usual. */
void __libnx_exception_handler(ThreadExceptionDump* c) {
    u64 base = (u64)__start__;
    FILE* f = fopen(CONF_DIR "/crash.txt", "w");
    if (!f) return;
    fprintf(f, "error_desc=0x%x far=0x%lx\npc=0x%lx elf+0x%lx\nlr=0x%lx elf+0x%lx\nsp=0x%lx\n",
            c->error_desc, c->far.x, c->pc.x, c->pc.x - base, c->lr.x, c->lr.x - base, c->sp.x);
    for (int i = 0; i < 29; i++) fprintf(f, "x%d=0x%lx\n", i, c->cpu_gprs[i].x);
    fclose(f);
}

int sshd_rand_seed(unsigned char* out, unsigned int sz) {
    randomGet(out, sz);
    return 0;
}

/* SFTP setstat calls these. The SD card (FAT/exFAT) has no owners or modes, and
   the Switch cannot set a file's times: say yes, so that cp -p, touch and
   file managers do not report a failure for a file that was written. */
int chown(const char* p, uid_t u, gid_t g) { (void)p; (void)u; (void)g; return 0; }
int fchown(int fd, uid_t u, gid_t g) { (void)fd; (void)u; (void)g; return 0; }
int chmod(const char* p, mode_t m) { struct stat st; (void)m; return stat(p, &st); }
int fchmod(int fd, mode_t m) { (void)fd; (void)m; return 0; }
int utimes(const char* p, const struct timeval t[2]) { struct stat st; (void)t; return stat(p, &st); }
int futimens(int fd, const struct timespec t[2]) { (void)fd; (void)t; return 0; }

/* ---- stat of files open for writing ------------------------------------ */

/* stat() opens the file to get its size, which the Switch refuses while the
   file is open for writing. sshfs asks for exactly that after each open, and
   fails the open if it gets no answer. So these replace newlib's open, close,
   stat and lstat: they remember what is open for writing and ask its handle. */
typedef struct OpenFile { struct OpenFile* next; int fd; char path[]; } OpenFile;
static OpenFile* g_writing;
static Mutex g_writing_lock;

int open(const char* path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = (flags & O_CREAT) ? va_arg(ap, int) : 0;
    va_end(ap);
    int fd = _open_r(_REENT, path, flags, mode);
    if (fd < 0 || (flags & O_ACCMODE) == O_RDONLY) return fd;
    OpenFile* f = malloc(sizeof *f + strlen(path) + 1);
    if (f) {
        f->fd = fd;
        strcpy(f->path, path);
        mutexLock(&g_writing_lock);
        f->next = g_writing;
        g_writing = f;
        mutexUnlock(&g_writing_lock);
    }
    return fd;
}

int close(int fd) {
    OpenFile* f = NULL;
    mutexLock(&g_writing_lock);
    for (OpenFile** p = &g_writing; *p; p = &(*p)->next)
        if ((*p)->fd == fd) { f = *p; *p = f->next; break; }
    mutexUnlock(&g_writing_lock);
    free(f);
    return _close_r(_REENT, fd);
}

int stat(const char* path, struct stat* st) {
    int r = _stat_r(_REENT, path, st), e = errno;
    if (r == 0) return 0;
    mutexLock(&g_writing_lock);  /* held for fstat, so that nobody closes fd */
    for (OpenFile* f = g_writing; f; f = f->next)
        if (!strcasecmp(f->path, path)) { r = fstat(f->fd, st); e = errno; break; }
    mutexUnlock(&g_writing_lock);
    errno = e;
    return r;
}

int lstat(const char* path, struct stat* st) { return stat(path, st); }  /* no links on FAT */

/* The Switch refuses to rename over a file that exists, which is how editors
   and file managers save. The old file steps aside, and goes only once the new
   one has its name. */
int rename(const char* from, const char* to) {
    int r = _rename_r(_REENT, from, to), e = errno;
    struct stat a, b;
    if (r == 0) return 0;
    if (strcasecmp(from, to) && !stat(from, &a) && !stat(to, &b) && S_ISREG(a.st_mode) && S_ISREG(b.st_mode)) {
        size_t n = strlen(to) + sizeof(".sshd-old");
        char* old = malloc(n);
        if (old) {
            snprintf(old, n, "%s.sshd-old", to);
            if (_rename_r(_REENT, to, old) == 0) {
                r = _rename_r(_REENT, from, to);
                e = errno;
                if (r == 0) unlink(old);
                else _rename_r(_REENT, old, to);
            }
            free(old);
        }
    }
    errno = e;
    return r;
}

/* ---- host key ---------------------------------------------------------- */

static void put_str(byte* buf, word32* n, const void* s, word32 len) {
    buf[(*n)++] = len >> 24; buf[(*n)++] = len >> 16;
    buf[(*n)++] = len >> 8;  buf[(*n)++] = len;
    memcpy(buf + *n, s, len);
    *n += len;
}

/* Loads the host key, generating it on first run. Writes its OpenSSH
   fingerprint to fp so the user can check it on first connect. */
static int host_key(byte* der, word32 cap, word32* derSz, char* fp, size_t fpSz) {
    ecc_key key;
    WC_RNG rng;
    word32 idx = 0;
    int ret = -1;

    FILE* f = fopen(HOST_KEY, "rb");
    *derSz = f ? fread(der, 1, cap, f) : 0;
    if (f) fclose(f);

    if (wc_ecc_init(&key) || wc_InitRng(&rng)) return -1;
    if (*derSz == 0) {
        say("Generating host key...");
#ifndef PLUGIN
        consoleUpdate(NULL);
#endif
        int n = -1;
        if (wc_ecc_make_key_ex(&rng, 32, &key, ECC_SECP256R1) == 0)
            n = wc_EccKeyToDer(&key, der, cap);
        if (n <= 0 || !(f = fopen(HOST_KEY, "wb"))) goto out;
        *derSz = n;
        bool ok = fwrite(der, 1, n, f) == (size_t)n;
        fclose(f);
        if (!ok) goto out;
    } else if (wc_EccPrivateKeyDecode(der, &idx, &key, *derSz)) {
        goto out;
    }

    byte q[72], blob[128], hash[WC_SHA256_DIGEST_SIZE], b64[64];
    word32 qSz = sizeof(q), n = 0, b64Sz = sizeof(b64);
    if (wc_ecc_export_x963(&key, q, &qSz)) goto out;
    put_str(blob, &n, "ecdsa-sha2-nistp256", 19);
    put_str(blob, &n, "nistp256", 8);
    put_str(blob, &n, q, qSz);
    if (wc_Sha256Hash(blob, n, hash) || Base64_Encode_NoNl(hash, sizeof(hash), b64, &b64Sz)) goto out;
    while (b64Sz && (b64[b64Sz - 1] == '=' || b64[b64Sz - 1] == 0)) b64Sz--;
    snprintf(fp, fpSz, "SHA256:%.*s", (int)b64Sz, b64);
    ret = 0;
out:
    wc_ecc_free(&key);
    wc_FreeRng(&rng);
    return ret;
}

/* ---- authentication ---------------------------------------------------- */

static int auth_types(WOLFSSH* ssh, void* ctx) {
    (void)ssh; (void)ctx;
    return WOLFSSH_USERAUTH_PUBLICKEY;
}

/* Accepts a key only if its blob matches a line of authorized_keys. wolfSSH
   checks the signature; this checks the key is one we trust. Lines with
   OpenSSH options (from=, command=, ...) never match, so they are refused
   rather than honoured partially. */
static int user_auth(byte type, WS_UserAuthData* d, void* ctx) {
    (void)ctx;
    if (type != WOLFSSH_USERAUTH_PUBLICKEY) return WOLFSSH_USERAUTH_FAILURE;

    const WS_UserAuthData_PublicKey* pk = &d->sf.publicKey;
    FILE* f = fopen(AUTH_KEYS, "r");
    if (!f) return WOLFSSH_USERAUTH_FAILURE;

    static __thread char line[8192];
    static __thread byte blob[4096];
    bool ok = false;
    while (!ok && fgets(line, sizeof(line), f)) {
        char* save;
        char* ktype = strtok_r(line, " \t\r\n", &save);
        char* b64 = strtok_r(NULL, " \t\r\n", &save);
        if (!ktype || !b64 || ktype[0] == '#') continue;
        word32 n = sizeof(blob);
        ok = Base64_Decode((byte*)b64, strlen(b64), blob, &n) == 0 &&
             n == pk->publicKeySz && memcmp(blob, pk->publicKey, n) == 0;
    }
    fclose(f);
    return ok ? WOLFSSH_USERAUTH_SUCCESS : WOLFSSH_USERAUTH_FAILURE;
}

/* ---- shell ------------------------------------------------------------- */

typedef struct {
    WOLFSSH* ssh;
    char cwd[1024];  /* "/..." on sdmc */
    bool tty;        /* interactive: translate \n to \r\n */
} Sess;

static int is_transient(WOLFSSH* ssh, int r) {
    int e = wolfSSH_get_error(ssh);
    return r == WS_REKEYING || r == WS_WINDOW_FULL || e == WS_WANT_READ ||
           e == WS_WANT_WRITE || e == WS_REKEYING || e == WS_WINDOW_FULL || e == WS_CHAN_RXD;
}

static bool send_all(Sess* s, const void* p, int n) {
    const byte* b = p;
    while (n > 0) {
        int r = wolfSSH_stream_send(s->ssh, (byte*)b, n);
        if (r > 0) { b += r; n -= r; continue; }
        if (!is_transient(s->ssh, r)) return false;
        wolfSSH_worker(s->ssh, NULL);   /* take in window adjusts / rekey */
    }
    return true;
}

static bool send_text(Sess* s, const char* t, int n) {
    if (!s->tty) return send_all(s, t, n);
    int start = 0;
    for (int i = 0; i < n; i++) {
        if (t[i] != '\n') continue;
        if (!send_all(s, t + start, i - start) || !send_all(s, "\r\n", 2)) return false;
        start = i + 1;
    }
    return send_all(s, t + start, n - start);
}

static void out(Sess* s, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 1) n = sizeof(buf) - 1;
    if (n > 0) send_text(s, buf, n);
}

/* Resolves arg against cwd into "sdmc:/a/b", handling . and .. */
static void resolve(const Sess* s, const char* arg, char* res, size_t sz) {
    char tmp[1024];
    char* parts[128];
    int np = 0;
    if (!arg || !*arg) arg = ".";
    if (!strncmp(arg, "sdmc:", 5)) arg += 5;
    snprintf(tmp, sizeof(tmp), arg[0] == '/' ? "%s" : "%s/%s", arg[0] == '/' ? arg : s->cwd, arg);

    char* save;
    for (char* t = strtok_r(tmp, "/", &save); t; t = strtok_r(NULL, "/", &save)) {
        if (!strcmp(t, ".")) continue;
        if (!strcmp(t, "..")) { if (np) np--; continue; }
        if (np < 128) parts[np++] = t;
    }
    size_t n = snprintf(res, sz, "sdmc:");
    if (!np) snprintf(res + n, sz - n, "/");
    for (int i = 0; i < np && n < sz; i++) n += snprintf(res + n, sz - n, "/%s", parts[i]);
}

/* Splits a line into words; "double quotes" keep spaces. -1 if over max. */
static int split(char* line, char** argv, int max) {
    int argc = 0;
    while (*line) {
        while (*line == ' ' || *line == '\t') line++;
        if (!*line) break;
        if (argc == max) return -1;
        char quote = *line == '"' ? *line++ : 0;
        argv[argc++] = line;
        while (*line && (quote ? *line != quote : (*line != ' ' && *line != '\t'))) line++;
        if (*line) *line++ = 0;
    }
    return argc;
}

static int cmd_ls(Sess* s, const char* path) {
    char dir[1024], full[1536];
    resolve(s, path, dir, sizeof(dir));
    DIR* d = opendir(dir);
    if (!d) { out(s, "ls: %s: cannot open\n", dir); return 1; }
    struct dirent* e;
    while ((e = readdir(d))) {
        struct stat st;
        snprintf(full, sizeof(full), "%s/%s", strcmp(dir, "sdmc:/") ? dir : "sdmc:", e->d_name);
        bool isdir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
        if (isdir) out(s, "d %12s  %s/\n", "", e->d_name);
        else       out(s, "- %12lld  %s\n", (long long)st.st_size, e->d_name);
    }
    closedir(d);
    return 0;
}

static int cmd_cat(Sess* s, const char* path) {
    char p[1024], buf[4096];
    resolve(s, path, p, sizeof(p));
    FILE* f = fopen(p, "rb");
    if (!f) { out(s, "cat: %s: cannot open\n", p); return 1; }
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        if (!send_text(s, buf, n)) break;
    fclose(f);
    return 0;
}

/* Waits ms for input. False once the user stops a running command (Ctrl-C, q)
   or the connection ends. An EOF does not count: `ssh -n` sends one at once. */
static bool keep_going(Sess* s, int ms) {
    byte b;
    if (wolfSSH_stream_peek(s->ssh, &b, 1) <= 0) {
        struct pollfd p = { .fd = wolfSSH_get_fd(s->ssh), .events = POLLIN };
        int pr = poll(&p, 1, ms);
        if (pr < 0 || (p.revents & (POLLERR | POLLNVAL))) return false;
        if (pr > 0) {
            int r = wolfSSH_worker(s->ssh, NULL);
            if (r < 0 && r != WS_CHAN_RXD && r != WS_EOF && !is_transient(s->ssh, r)) return false;
        }
    }
    while (wolfSSH_stream_peek(s->ssh, &b, 1) > 0) {
        if (wolfSSH_stream_read(s->ssh, &b, 1) <= 0) return false;
        if (b == 0x03 || b == 0x04 || b == 'q') return false;
    }
    return running;
}

/* ---- virtual controller ------------------------------------------------ */

/* One controller for all connections, so that one can hold R while another
   presses A. It is added on first use and removed once unused for a minute:
   while it exists it takes a player number. */
#define PAD_PRO2 35               /* the Switch 2 Pro Controller; the older types have no C button */
#define PAD_C    (1ul << 41)      /* found by trying codes until GameChat opened */

static struct {
    Mutex lock;
    bool on;
    int users;
    u8 type;                      /* HidDeviceType; 0 for PAD_PRO2 */
    u64 idle_since;               /* seconds */
    void* work;
    HiddbgHdlsSessionId session;
    HiddbgHdlsHandle handle;
    HiddbgHdlsState state;
} g_pad;

static u64 now_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000; }

static void pad_remove(void) {
    hiddbgDetachHdlsVirtualDevice(g_pad.handle);
    hiddbgReleaseHdlsWorkBuffer(g_pad.session);
    hiddbgExit();
    free(g_pad.work);
    g_pad.work = NULL;
    g_pad.on = false;
}

static Result pad_add(void) {
    const HiddbgHdlsDeviceInfo info = {
        .deviceType = g_pad.type ? g_pad.type : PAD_PRO2, .npadInterfaceType = HidNpadInterfaceType_Bluetooth,
        .singleColorBody = RGBA8_MAXALPHA(40, 120, 200), .singleColorButtons = RGBA8_MAXALPHA(255, 255, 255),
        .colorLeftGrip = RGBA8_MAXALPHA(40, 120, 200), .colorRightGrip = RGBA8_MAXALPHA(40, 120, 200),
    };
    LOG("pad: open hid:dbg");
    Result rc = hiddbgInitialize();
    if (R_FAILED(rc)) return rc;
    g_pad.work = memalign(0x1000, 0x1000);
    rc = g_pad.work ? hiddbgAttachHdlsWorkBuffer(&g_pad.session, g_pad.work, 0x1000)
                    : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    if (R_SUCCEEDED(rc)) {
        rc = hiddbgAttachHdlsVirtualDevice(&g_pad.handle, &info);
        if (R_FAILED(rc)) hiddbgReleaseHdlsWorkBuffer(g_pad.session);
    }
    if (R_FAILED(rc)) {
        hiddbgExit();
        free(g_pad.work);
        g_pad.work = NULL;
        return rc;
    }
    g_pad.state = (HiddbgHdlsState){ .battery_level = 4, .flags = BIT(0) };
    g_pad.on = true;
    return 0;
}

static bool pad_begin(Sess* s) {
    bool there = false, added = false;
    Result rc = 0;
    mutexLock(&g_pad.lock);
    /* Sleep mode may have removed it. */
    if (g_pad.on && (R_FAILED(hiddbgIsHdlsVirtualDeviceAttached(g_pad.session, g_pad.handle, &there)) || !there))
        pad_remove();
    if (!g_pad.on) {
        rc = pad_add();
        added = true;
        LOG("pad: add controller: 0x%x", rc);
    }
    if (R_SUCCEEDED(rc)) g_pad.users++;
    mutexUnlock(&g_pad.lock);
    if (R_FAILED(rc)) { out(s, "cannot add a virtual controller: 0x%x\n", rc); return false; }
    if (added) svcSleepThread(1000000000);      /* until the system has given it a player number */
    return true;
}

static void pad_end(void) {
    mutexLock(&g_pad.lock);
    g_pad.users--;
    g_pad.idle_since = now_ms() / 1000;
    mutexUnlock(&g_pad.lock);
}

/* Called by the main loop. Never waits: opening hid:dbg could hang. */
static void pad_idle(bool stop) {
    if (!mutexTryLock(&g_pad.lock)) return;
    if (g_pad.on && (stop || (!g_pad.users && now_ms() / 1000 - g_pad.idle_since >= 60))) {
        pad_remove();
        LOG("pad: controller removed");
    }
    mutexUnlock(&g_pad.lock);
}

/* Presses or lets go of buttons, and moves the left (0) or right (1) stick. */
static bool pad_set(Sess* s, u64 buttons, bool down, int stick, s32 x, s32 y) {
    mutexLock(&g_pad.lock);
    if (down) g_pad.state.buttons |= buttons; else g_pad.state.buttons &= ~buttons;
    if (stick == 0) g_pad.state.analog_stick_l = (HidAnalogStickState){ x, y };
    if (stick == 1) g_pad.state.analog_stick_r = (HidAnalogStickState){ x, y };
    Result rc = g_pad.on ? hiddbgSetHdlsState(g_pad.handle, &g_pad.state) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    mutexUnlock(&g_pad.lock);
    if (R_FAILED(rc)) out(s, "the virtual controller failed: 0x%x\n", rc);
    return R_SUCCEEDED(rc);
}

static const struct { const char* name; u64 bit; } pad_names[] = {
    {"A", HidNpadButton_A}, {"B", HidNpadButton_B}, {"X", HidNpadButton_X}, {"Y", HidNpadButton_Y},
    {"L", HidNpadButton_L}, {"R", HidNpadButton_R}, {"ZL", HidNpadButton_ZL}, {"ZR", HidNpadButton_ZR},
    {"PLUS", HidNpadButton_Plus}, {"MINUS", HidNpadButton_Minus},
    {"UP", HidNpadButton_Up}, {"DOWN", HidNpadButton_Down}, {"LEFT", HidNpadButton_Left}, {"RIGHT", HidNpadButton_Right},
    {"LS", HidNpadButton_StickL}, {"RS", HidNpadButton_StickR},
    {"HOME", HiddbgNpadButton_Home}, {"CAPTURE", HiddbgNpadButton_Capture}, {"C", PAD_C},
    {"LSL", HidNpadButton_LeftSL}, {"LSR", HidNpadButton_LeftSR}, {"RSL", HidNpadButton_RightSL}, {"RSR", HidNpadButton_RightSR},
};
#define PAD_NAMES (sizeof(pad_names) / sizeof(pad_names[0]))

/* "A", "l+r", "home", or a code such as "0x20"; 0 if a name is unknown. */
static u64 pad_buttons(const char* text) {
    u64 all = 0;
    for (;;) {
        size_t n = strcspn(text, "+"), i = 0;
        if (!strncasecmp(text, "0x", 2)) {
            char* end;
            u64 code = strtoull(text, &end, 16);
            if (end != text + n || !code) return 0;
            all |= code;
        } else {
            while (i < PAD_NAMES && (strlen(pad_names[i].name) != n || strncasecmp(pad_names[i].name, text, n))) i++;
            if (i == PAD_NAMES) return 0;
            all |= pad_names[i].bit;
        }
        if (!text[n]) return all;
        text += n + 1;
    }
}

/* "up", or percentages right and up: "70,-30". */
static bool pad_direction(const char* text, s32* x, s32* y) {
    static const struct { const char* name; int x, y; } dirs[] = {
        {"up", 0, 100}, {"down", 0, -100}, {"left", -100, 0}, {"right", 100, 0},
    };
    int px = 101, py = 101, used = 0;
    for (int i = 0; i < 4; i++) if (!strcasecmp(text, dirs[i].name)) { px = dirs[i].x; py = dirs[i].y; }
    if (px == 101 && (sscanf(text, "%4d,%4d%n", &px, &py, &used) != 2 || text[used])) return false;
    if (px < -100 || px > 100 || py < -100 || py > 100) return false;
    *x = px * JOYSTICK_MAX / 100;
    *y = py * JOYSTICK_MAX / 100;
    return true;
}

/* "2s", "0.5s", "300ms" to milliseconds; 0 unless within a minute. */
static int pad_time(const char* text) {
    char* end;
    double v = strtod(text, &end);
    if (!strcmp(end, "s")) v *= 1000;
    else if (strcmp(end, "ms")) return 0;
    return v >= 1 && v <= 60000 ? (int)v : 0;
}

/* Waits; false once the user stops the command or the connection ends. */
static bool pad_wait(Sess* s, int ms) {
    for (u64 end = now_ms() + ms, now; (now = now_ms()) < end;)
        if (!keep_going(s, end - now)) return false;
    return true;
}

/* press <buttons>...   hold <buttons> <time>   stick <left|right> <direction> [time] */
static int cmd_pad(Sess* s, int argc, char** argv) {
    const char* c = argv[0];
    int ms = 100, stick = -1;
    s32 x = 0, y = 0;
    if (!strcmp(c, "press")) {
        if (argc < 2) goto usage;
        for (int i = 1; i < argc; i++) if (!pad_buttons(argv[i])) goto usage;
    } else if (!strcmp(c, "hold")) {
        if (argc != 3 || !pad_buttons(argv[1]) || !(ms = pad_time(argv[2]))) goto usage;
        argc = 2;
    } else {
        if (argc < 3 || argc > 4) goto usage;
        if (!strcasecmp(argv[1], "left")) stick = 0;
        else if (!strcasecmp(argv[1], "right")) stick = 1;
        ms = argc == 4 ? pad_time(argv[3]) : 200;
        if (stick < 0 || !ms || !pad_direction(argv[2], &x, &y)) goto usage;
        argc = 2;
    }

    if (!pad_begin(s)) return 1;
    bool ok = true;
    for (int i = 1; ok && i < argc; i++) {
        u64 b = stick < 0 ? pad_buttons(argv[i]) : 0;
        ok = pad_set(s, b, true, stick, x, y);
        if (ok) ok = pad_wait(s, ms);
        if (!pad_set(s, b, false, stick, 0, 0)) ok = false;    /* always let go */
        if (ok) ok = pad_wait(s, 100);
    }
    pad_end();
    return ok ? 0 : 1;
usage:
    out(s, "press <buttons>...         press A    press L+R    press DOWN DOWN A\n"
           "hold <buttons> <time>      hold R 5s\n"
           "stick <left|right> <up|down|left|right|x,y> [time]\n"
           "                           stick left up 500ms    stick right 70,-30 1s\n"
           "Buttons: A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT RIGHT LS RS HOME CAPTURE C\n"
           "         LSL LSR RSL RSR (the Joy-Cons' side buttons), or a code: 0x20\n"
           "Times: up to 60s\n");
    return 1;
}

/* buttons [time]: shows what the connected controllers send, to find the codes
   of buttons that have no name here. */
static int cmd_buttons(Sess* s, int argc, char** argv) {
    int ms = argc > 1 ? pad_time(argv[1]) : 10000;
    if (!ms) { out(s, "buttons [time]\n"); return 1; }
    if (!pad_begin(s)) return 1;
    struct { u64 handle, buttons; } last[16] = {0};
    Result rc = 0;
    out(s, "Press buttons on a controller now (Ctrl-C stops).\n");
    for (u64 end = now_ms() + ms; now_ms() < end && keep_going(s, 20);) {
        HiddbgHdlsStateList list;
        mutexLock(&g_pad.lock);
        rc = hiddbgDumpHdlsStates(g_pad.session, &list);
        mutexUnlock(&g_pad.lock);
        if (R_FAILED(rc)) { out(s, "failed: 0x%x\n", rc); break; }
        for (int i = 0; i < list.total_entries && i < 16; i++) {
            u64 h = list.entries[i].handle.handle, b = list.entries[i].state.buttons;
            if (last[i].handle != h) out(s, "controller %d: type %u\n", i, list.entries[i].device.deviceType);
            if (last[i].handle != h || last[i].buttons != b) {
                char names[160] = "";
                for (size_t k = 0; k < PAD_NAMES; k++)
                    if (b & pad_names[k].bit) snprintf(names + strlen(names), sizeof(names) - strlen(names), " %s", pad_names[k].name);
                out(s, "controller %d: 0x%lx%s\n", i, (unsigned long)b, names);
            }
            last[i].handle = h;
            last[i].buttons = b;
        }
    }
    pad_end();
    return R_FAILED(rc);
}

/* pad off: removes the virtual controller now. pad <type>: which HidDeviceType to add next. */
static int cmd_padtype(Sess* s, const char* x) {
    int type = x ? atoi(x) : 0;
    if (!x || (strcmp(x, "off") && (type < 1 || type > 63))) {
        out(s, "pad off | pad <controller type, 35 is a Pro Controller 2>\n");
        return 1;
    }
    mutexLock(&g_pad.lock);
    bool busy = g_pad.users > 0;
    if (!busy) {
        if (g_pad.on) pad_remove();
        if (type) g_pad.type = type;
    }
    mutexUnlock(&g_pad.lock);
    if (busy) out(s, "pad: in use by another command\n");
    return busy;
}

/* ---- screen ------------------------------------------------------------ */

#define SCREEN_1080P 0x20200
#define SCREEN_720P  0x20100
#define SCREEN_NONE  0x10d310     /* no game or app is showing: the HOME Menu, a loading screen */
#define SCREEN_SIZE  0x104110     /* the screen has the other resolution */

/* caps2:s 101: a JPEG of the screen, straight to memory. It lowers the quality
   until the picture fits. The call was found by the Chlorine and SimpleStreamer
   projects. While caps2:s is open the Capture button does nothing. */
static Result screen_get(Service* caps, u32* mode, byte* buf, size_t cap, u64* size) {
    Result rc = 0;
    for (int i = 0; i < 2; i++) {
        *size = 0;
        rc = serviceDispatchInOut(caps, 101, *mode, *size,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out | SfBufferAttr_HipcMapTransferAllowsNonSecure },
            .buffers = { { buf, cap } });
        if (rc != SCREEN_SIZE) break;
        *mode = *mode == SCREEN_1080P ? SCREEN_720P : SCREEN_1080P;
    }
    return R_SUCCEEDED(rc) && (!*size || *size > cap) ? MAKERESULT(Module_Libnx, LibnxError_BadInput) : rc;
}

#define ALBUM "sdmc:/Nintendo/Album"

/* The newest picture, Album/<year>/<month>/<day>/<time>-<id>.jpg; "" if none.
   All names start with the date or time, so the newest is the last by name. */
static void album_newest(char* path, size_t sz) {
    snprintf(path, sz, "%s", ALBUM);
    for (int level = 0; level < 4; level++) {
        char best[256] = "";
        DIR* d = opendir(path);
        if (!d) break;
        struct dirent* e;
        while ((e = readdir(d))) {
            size_t n = strlen(e->d_name);
            bool jpg = n > 4 && !strcasecmp(e->d_name + n - 4, ".jpg");
            if (*e->d_name >= '0' && *e->d_name <= '9' && jpg == (level == 3) && strcmp(e->d_name, best) > 0)
                snprintf(best, sizeof(best), "%s", e->d_name);
        }
        closedir(d);
        if (!*best) break;
        size_t len = strlen(path);
        snprintf(path + len, sz - len, "/%s", best);
        if (level == 3) return;
    }
    *path = 0;
}

/* For the HOME Menu, which screen_get cannot see: presses the Capture button,
   sends the picture that the system saves in the album, and deletes it.
   ponytail: finds the picture by name, so one that the user takes in the same
   second could be mistaken for it, and setting the clock back hides it. */
static bool screen_from_album(Sess* s) {
    char before[512], path[512];
    char* press[] = { "press", "CAPTURE" };
    byte buf[4096];
    FILE* f = NULL;
    album_newest(before, sizeof(before));
    if (cmd_pad(s, 2, press)) return false;
    for (u64 end = now_ms() + 5000; !f && now_ms() < end; svcSleepThread(100000000)) {
        album_newest(path, sizeof(path));
        /* it does not open while the system still writes it */
        if (*path && strcmp(path, before) > 0) f = fopen(path, "rb");
    }
    if (!f) return false;
    size_t n, total = 0;
    bool sent = true;
    while (sent && (n = fread(buf, 1, sizeof(buf), f)) > 0) { sent = send_all(s, buf, n); total += n; }
    sent = sent && total && !ferror(f);
    fclose(f);
    if (sent) unlink(path);
    return sent;
}

static void to_stderr(Sess* s, const char* text) {      /* stdout is the picture */
    wolfSSH_extended_data_send(s->ssh, (byte*)text, strlen(text));
}

/* screenshot: one picture. video [KB]: pictures one after another (MJPEG) of at
   most that size, until the user stops it. */
static int cmd_screen(Sess* s, bool video, const char* x) {
    static Mutex lock;
    int kb = video ? (x ? atoi(x) : 400) : 1024;
    if (s->tty || (x && !video) || kb < 50 || kb > 1024) {
        out(s, video ? "Run it from your PC: ssh -p 2222 switch@<console IP> video [50-1024 KB per picture] | ffplay -f mjpeg -\n"
                     : "Run it from your PC: ssh -p 2222 switch@<console IP> screenshot > screen.jpg\n");
        return 1;
    }
    if (!mutexTryLock(&lock)) { out(s, "another connection is watching\n"); return 1; }
    size_t cap = kb * 1024;
    byte* buf = memalign(0x1000, cap);
    Service caps = {0};
    Result rc = buf ? smGetService(&caps, "caps2:s") : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    bool open = R_SUCCEEDED(rc), sent = false;
    u64 start = now_ms(), get_ms = 0, bytes = 0, size;
    long frames = 0;
    u32 mode = SCREEN_1080P;
    for (int tries = 0; open; ) {
        u64 t = now_ms();
        rc = screen_get(&caps, &mode, buf, cap, &size);
        get_ms += now_ms() - t;
        if (R_SUCCEEDED(rc)) {
            sent = send_all(s, buf, size);
            if (!sent) break;
            frames++;
            bytes += size;
            tries = 0;
        } else if (++tries == 5) {
            if (!video) break;
            to_stderr(s, "video: waiting for a game or app (the HOME Menu cannot be shown)\n");
        }
        if (R_SUCCEEDED(rc) && !video) break;
        if (!keep_going(s, R_SUCCEEDED(rc) ? 0 : 50)) break;
    }
    if (open) serviceClose(&caps);              /* first: Capture works again only now */
    free(buf);
    u64 ms = now_ms() - start;
    LOG("%s: 0x%x, %ld pictures, %lu KB in %lu ms, %lu of them taking pictures", video ? "video" : "screenshot",
        rc, frames, (unsigned long)(bytes / 1024), (unsigned long)ms, (unsigned long)get_ms);
    if (!video && rc == SCREEN_NONE && screen_from_album(s)) frames++;
    if (!frames && rc) {
        char msg[64];
        snprintf(msg, sizeof(msg), "cannot take a picture: 0x%x\n", rc);
        to_stderr(s, msg);
    }
    mutexUnlock(&lock);
    return !frames;
}

/* ---- commands ---------------------------------------------------------- */

/* Sends the last 4 KB of a file, from a line start, and with follow also what
   is added later. The file is open only while a block is read, so that the app
   writing it can still open it.
   ponytail: polls twice a second; an app that opens its log in that instant can
   still be refused, and a log the app keeps open cannot be read at all. */
static int cmd_tail(Sess* s, const char* path, bool follow) {
    char p[1024], buf[4096];
    long pos = -1;
    bool waiting = false;
    resolve(s, path, p, sizeof(p));
    for (;;) {
        size_t n = 0, skip = 0;
        FILE* f = fopen(p, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            bool first = pos < 0;
            if (first) pos = size > (long)sizeof(buf) ? size - (long)sizeof(buf) : 0;
            if (size < pos) pos = 0;          /* the app started its log afresh */
            fseek(f, pos, SEEK_SET);
            n = fread(buf, 1, sizeof(buf), f);
            fclose(f);
            if (first && pos > 0) {
                char* nl = memchr(buf, '\n', n);
                if (nl) skip = nl + 1 - buf;
            }
            pos += n;
        } else if (!follow) {
            out(s, "tail: %s: cannot open\n", p);
            return 1;
        } else if (pos < 0 && !waiting) {
            out(s, "tail: %s: cannot open yet, waiting (Ctrl-C stops)\n", p);
            waiting = true;
        }
        if (n > skip && !send_text(s, buf + skip, n - skip)) return 1;
        if (!follow) return 0;
        if (!keep_going(s, n == sizeof(buf) ? 0 : 500)) return 0;
    }
}

/* Runs one command line. Returns the exit status, or -1 to end the session. */
static int run_cmd(Sess* s, char* line) {
    char* argv[32];
    char a[1024], b[1024];
    int argc = split(line, argv, 32);
    if (argc < 0) { out(s, "too many words\n"); return 1; }
    if (!argc) return 0;
    const char* c = argv[0];
    const char* x = argc > 1 ? argv[1] : NULL;

    if (!strcmp(c, "exit") || !strcmp(c, "logout")) return -1;
    if (!strcmp(c, "help")) {
        out(s, "ls [dir]  cd [dir]  pwd  cat <file>  tail [-f] <file>\n"
               "mkdir <dir>  rmdir <dir>  rm <file>  mv <from> <to>\n"
               "launch <nro> [arg]  exit\n"
               "press <buttons>...  hold <buttons> <time>  stick <left|right> <direction> [time]\n"
               "buttons [time]  pad off  screenshot  video\n"
               "Paths are on the SD card. Use sftp/scp to copy files.\n");
        return 0;
    }
    if (!strcmp(c, "pwd")) { out(s, "%s\n", s->cwd); return 0; }
    if (!strcmp(c, "ls"))  return cmd_ls(s, x);
    if (!strcmp(c, "cd")) {
        struct stat st;
        resolve(s, x ? x : "/", a, sizeof(a));
        if (stat(a, &st) || !S_ISDIR(st.st_mode)) { out(s, "cd: %s: not a directory\n", a); return 1; }
        snprintf(s->cwd, sizeof(s->cwd), "%s", a + 5);
        return 0;
    }
    if (!strcmp(c, "launch")) {
#ifdef PLUGIN
        out(s, "launch: only the sshd app can do this. A plugin has its own process,\n"
               "and homebrew starts in the game's.\n");
        return 1;
#endif
        if (!x) { out(s, "launch: need an .nro path\n"); return 1; }
        resolve(s, x, a, sizeof(a));
        snprintf(g_next_path, sizeof(g_next_path), "%s", a);
        snprintf(g_next_argv, sizeof(g_next_argv), "%s%s%s", a, argc > 2 ? " " : "", argc > 2 ? argv[2] : "");
        g_launch = true;
        out(s, "launching %s when this session closes; sshd exits\n", a);
        return 0;
    }
    if (!strcmp(c, "press") || !strcmp(c, "hold") || !strcmp(c, "stick")) return cmd_pad(s, argc, argv);
    if (!strcmp(c, "buttons")) return cmd_buttons(s, argc, argv);
    if (!strcmp(c, "pad")) return cmd_padtype(s, x);
    if (!strcmp(c, "screenshot") || !strcmp(c, "video")) return cmd_screen(s, *c == 'v', x);
    if (!strcmp(c, "tail")) {
        bool follow = x && !strcmp(x, "-f");
        if (follow) x = argc > 2 ? argv[2] : NULL;
        if (x) return cmd_tail(s, x, follow);
    }
    if (!x) { out(s, "%s: missing argument (try help)\n", c); return 1; }
    resolve(s, x, a, sizeof(a));
    int r;
    if      (!strcmp(c, "cat"))   return cmd_cat(s, x);
    else if (!strcmp(c, "mkdir")) r = mkdir(a, 0777);
    else if (!strcmp(c, "rmdir")) r = rmdir(a);
    else if (!strcmp(c, "rm"))    r = unlink(a);
    else if (!strcmp(c, "mv")) {
        if (argc < 3) { out(s, "mv: need <from> <to>\n"); return 1; }
        resolve(s, argv[2], b, sizeof(b));
        r = rename(a, b);
    } else { out(s, "%s: unknown command (try help)\n", c); return 127; }
    if (r) out(s, "%s: %s: failed\n", c, a);
    return r ? 1 : 0;
}

static void prompt(Sess* s) { out(s, "switch2:%s$ ", s->cwd); }

static void shell(Sess* s) {
    char line[512];
    byte in[256], prev = 0;
    int len = 0, esc = 0;
    out(s, "Switch 2 sshd. Type 'help' for commands.\n");
    prompt(s);
    for (;;) {
        int r = wolfSSH_stream_read(s->ssh, in, sizeof(in));
        if (r <= 0) {
            if (running && is_transient(s->ssh, r)) continue;
            return;
        }
        for (int i = 0; i < r; prev = in[i++]) {
            byte c = in[i];
            if (esc) {                       /* skip ESC [ ... final-byte (arrow keys etc.) */
                if (esc == 1 && c == '[') esc = 2;
                else if (esc == 1 || (c >= 0x40 && c <= 0x7e)) esc = 0;
                continue;
            }
            if (c == 0x1b) { esc = 1; continue; }
            if (c == '\n' && prev == '\r') continue;
            if (c == '\r' || c == '\n') {
                out(s, "\n");
                line[len] = 0;
                len = 0;
                if (run_cmd(s, line) < 0) return;
                prompt(s);
            } else if (c == 0x7f || c == 0x08) {
                if (len) { len--; send_all(s, "\b \b", 3); }
            } else if (c == 0x03) {
                len = 0;
                out(s, "^C\n");
                prompt(s);
            } else if (c == 0x04) {
                if (!len) return;
            } else if (c >= 0x20 && len < (int)sizeof(line) - 1) {
                line[len++] = c;
                send_all(s, &c, 1);
            }
        }
    }
}

/* ---- SFTP -------------------------------------------------------------- */

/* Serves SFTP until the client leaves: pending replies first, then any
   packets on the socket, then any request the channel holds. */
static void sftp(WOLFSSH* ssh) {
    int fd = wolfSSH_get_fd(ssh), ret = WS_SUCCESS, err;
    byte peek;
    while (running) {
        if (wolfSSH_SFTP_PendingSend(ssh)) {
            ret = wolfSSH_SFTP_read(ssh);
            err = wolfSSH_get_error(ssh);
            if (err == WS_EOF) return;
            if (err == WS_WANT_WRITE) continue;
        }

        /* Clients pipeline requests, and wolfSSH queues any it meets on the
           socket while sending. Waiting on the socket then would stall each
           one for the full timeout. A pending send does need the wait: it is
           short of window until the client's next packet. */
        bool queued = !wolfSSH_SFTP_PendingSend(ssh) && wolfSSH_stream_peek(ssh, NULL, 1) > 0;
        struct pollfd p = { .fd = fd, .events = POLLIN };
        int pr = poll(&p, 1, queued ? 0 : 1000);
        if (pr < 0 || (p.revents & (POLLERR | POLLNVAL))) return;
        if (pr > 0 || ret == WS_WANT_READ || ret == WS_WANT_WRITE) {
            ret = wolfSSH_worker(ssh, NULL);
            err = wolfSSH_get_error(ssh);
            if (ret == WS_REKEYING) continue;
            if (err == WS_WANT_READ || err == WS_WANT_WRITE || err == WS_WINDOW_FULL) { ret = err; continue; }
            if (err == WS_EOF) {
                int pk = wolfSSH_stream_peek(ssh, NULL, 1);
                if (pk != WS_REKEYING && pk <= 0) return;
            }
            if (ret != WS_SUCCESS && ret != WS_CHAN_RXD && ret != WS_EOF) return;
        }

        ret = wolfSSH_stream_peek(ssh, &peek, 1);
        if (ret > 0) {
            ret = wolfSSH_SFTP_read(ssh);
            err = wolfSSH_get_error(ssh);
            if (err == WS_EOF) return;
            if (is_transient(ssh, ret)) ret = err;
            else if (ret < 0) return;
        } else if (ret < 0 && ret != WS_REKEYING) {
            if (wolfSSH_get_error(ssh) == WS_EOF) return;
            WOLFSSH_CHANNEL* ch = wolfSSH_ChannelNext(ssh, NULL);
            if (!ch || wolfSSH_ChannelGetEof(ch)) return;
        }
    }
}

/* ---- sessions ---------------------------------------------------------- */

typedef struct {
    Thread thread;
    int fd;
    char peer[INET_ADDRSTRLEN];
    bool used;
    volatile bool done;
} Slot;

static Slot slots[MAX_SESSIONS];

static void session(Slot* slot) {
    WOLFSSH* ssh = wolfSSH_new(g_ctx);
    if (!ssh) return;
    wolfSSH_set_fd(ssh, slot->fd);

    int ret = wolfSSH_accept(ssh);
    struct timeval none = { 0, 0 };
    setsockopt(slot->fd, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof(none));

    if (ret == WS_SFTP_COMPLETE) {
        say("%s: sftp (%s)", slot->peer, wolfSSH_GetUsername(ssh));
        wolfSSH_SFTP_SetDefaultPath(ssh, "/");
        sftp(ssh);
    } else if (ret == WS_SUCCESS) {
        Sess s = { .ssh = ssh, .cwd = "/" };
        int status = 0;
        switch (wolfSSH_GetSessionType(ssh)) {
        case WOLFSSH_SESSION_SHELL:
            say("%s: shell (%s)", slot->peer, wolfSSH_GetUsername(ssh));
            s.tty = true;
            shell(&s);
            break;
        case WOLFSSH_SESSION_EXEC: {
            char cmd[512];
            int len = snprintf(cmd, sizeof(cmd), "%s", wolfSSH_GetSessionCommand(ssh));
            say("%s: exec %s", slot->peer, cmd);
            if (len < (int)sizeof(cmd)) status = run_cmd(&s, cmd);
            else { out(&s, "the command is too long\n"); status = 1; }    /* cut short it could name another file */
            break;
        }
        default:
            status = 1;
        }
        wolfSSH_stream_exit(ssh, status < 0 ? 0 : status);
    } else {
        say("%s: rejected (%s)", slot->peer, wolfSSH_ErrorToName(wolfSSH_get_error(ssh)));
    }
    wolfSSH_shutdown(ssh);
    wolfSSH_free(ssh);
}

static void session_thread(void* arg) {
    Slot* slot = arg;
    session(slot);
    say("%s: closed", slot->peer);
    slot->done = true;
}

/* Joins finished sessions; with stop, ends the live ones first. */
static void reap(bool stop) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        Slot* s = &slots[i];
        if (!s->used || (!stop && !s->done)) continue;
        if (!s->done) shutdown(s->fd, SHUT_RDWR);
        threadWaitForExit(&s->thread);
        threadClose(&s->thread);
        close(s->fd);
        s->used = false;
    }
}

/* False if the listening socket itself no longer works. */
static bool accept_one(int lfd) {
    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    int fd = accept(lfd, (struct sockaddr*)&a, &al);
    if (fd < 0) return false;

    Slot* slot = NULL;
    for (int i = 0; i < MAX_SESSIONS && !slot; i++)
        if (!slots[i].used) slot = &slots[i];
    if (!slot) { close(fd); say("Busy: refused a connection"); return true; }

    /* ponytail: 30 s per read during login stops a silent client holding a
       slot; a slow trickle still can, fine on a home LAN. */
    struct timeval tv = { 30, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    /* A PC that sleeps or leaves the network never says goodbye: drop it after
       about two minutes, or four of those would lock everyone out. */
    int on = 1, idle = 60, every = 15, tries = 4;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    /* Otherwise small replies and window updates wait for the client's delayed
       ACK, 40 ms or more each, and uploads crawl. */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &every, sizeof(every));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &tries, sizeof(tries));
    *slot = (Slot){ .fd = fd, .used = true };
    inet_ntop(AF_INET, &a.sin_addr, slot->peer, sizeof(slot->peer));
    if (R_FAILED(threadCreate(&slot->thread, session_thread, slot, NULL, STACK_SIZE, 0x2C, -2)) ||
        R_FAILED(threadStart(&slot->thread))) {
        close(fd);
        slot->used = false;
    }
    return true;
}

/* ---- setup ------------------------------------------------------------- */

static Result net_init(void) {
    SocketInitConfig c = *socketGetDefaultInitConfig();
    /* A thread that waits in recv or poll occupies a BSD session. */
    c.num_bsd_sessions = MAX_SESSIONS + 1;
#ifdef PLUGIN
    c.tcp_tx_buf_size = c.tcp_rx_buf_size = 0x10000;
    c.tcp_tx_buf_max_size = c.tcp_rx_buf_max_size = 0x20000;
    c.udp_tx_buf_size = c.udp_rx_buf_size = 0;
    c.sb_efficiency = 3;   /* 768 KiB from the heap */
    c.bsd_service_type = BsdServiceType_Auto;
#endif
    return socketInitialize(&c);
}

/* Starts wolfSSH with the host key, and writes the key's fingerprint to fp. */
static bool ssh_init(char* fp, size_t fpSz) {
    static byte der[512];
    word32 derSz;
    if (wolfSSH_Init() != WS_SUCCESS || !(g_ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, NULL))) {
        say("wolfSSH init failed");
        return false;
    }
    wolfSSH_CTX_SetWindowPacketSize(g_ctx, WINDOW_SIZE, 0);
    if (host_key(der, sizeof(der), &derSz, fp, fpSz) ||
        wolfSSH_CTX_UsePrivateKey_buffer(g_ctx, der, derSz, WOLFSSH_FORMAT_ASN1) != WS_SUCCESS) {
        say("Host key failed (%s)", HOST_KEY);
        return false;
    }
    wolfSSH_SetUserAuth(g_ctx, user_auth);
    wolfSSH_SetUserAuthTypes(g_ctx, auth_types);
    return true;
}

/* Returns the listening socket, or -1. */
static int listen_on(int port) {
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = INADDR_ANY };
    int one = 1, fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) || listen(fd, 4)) {
        LOG("cannot listen on port %d: errno %d", port, errno);
        close(fd);
        return -1;
    }
    return fd;
}

/* ---- main -------------------------------------------------------------- */

#ifdef PLUGIN

/* Serves for as long as the console is on. Sleep mode or a network change can
   break the listening socket, so it is opened again whenever it fails. */
static void serve(void* arg) {
    (void)arg;
    char fp[64];
    Result rc = net_init();
    if (R_FAILED(rc)) { LOG("sockets failed: 0x%x", rc); return; }
    if (!ssh_init(fp, sizeof(fp))) return;
    LOG("host key %s", fp);
    if (access(AUTH_KEYS, R_OK)) LOG("no %s yet: nobody can log in", AUTH_KEYS);

    for (int lfd = -1;;) {
        if (lfd < 0) {
            if ((lfd = listen_on(PORT)) < 0) { svcSleepThread(10000000000); continue; }
            LOG("listening on port %d", PORT);
        }
        struct pollfd p = { .fd = lfd, .events = POLLIN };
        int pr = poll(&p, 1, 1000);
        if (pr < 0 || (pr > 0 && (!(p.revents & POLLIN) || !accept_one(lfd)))) {
            LOG("listening socket failed: errno %d", errno);
            close(lfd);
            lfd = -1;
            svcSleepThread(1000000000);
        }
        reap(false);
        pad_idle(false);
    }
}

int main(void) {
    // kaiHEN waits up to 5 s for `ready`, so say it before the slow work.
    Handle ready;
    Result rc = pluginRuntimeInitialize(&ready);
    if (R_FAILED(rc)) return rc;
    rc = fsInitialize();
    if (R_SUCCEEDED(rc)) rc = fsdevMountSdmc();
    svcSignalEvent(ready);
    if (R_SUCCEEDED(rc)) {
        chdir("sdmc:/");
        mkdir("sdmc:/switch", 0777);
        mkdir(CONF_DIR, 0777);
        remove(CONF_DIR "/" LOG_NAME);
        LOG("plugin start base=0x%lx", (u64)__start__);
        // The main thread's stack is only 64 KiB.
        Thread t;
        rc = threadCreate(&t, serve, NULL, NULL, STACK_SIZE, 0x2C, -2);
        if (R_SUCCEEDED(rc)) rc = threadStart(&t);
        if (R_SUCCEEDED(rc)) threadWaitForExit(&t);
        LOG("plugin stopped: 0x%x", rc);
    }
    pluginRuntimeExit();
    return rc;
}

#else

int main(void) {
    char fp[64];
    int lfd = -1, port = PORT;

    mkdir(CONF_DIR, 0777);
    remove(CONF_DIR "/crash.txt");
    remove(CONF_DIR "/" LOG_NAME);
    LOG("start base=0x%lx", (u64)__start__);
    {   // what the loader says about the program that ran before us
        FILE* f = fopen(CONF_DIR "/lastload.txt", "w");
        u64 pid = 0;
        svcGetProcessId(&pid, CUR_PROCESS_HANDLE);
        if (f) { fprintf(f, "last load %#x pid %lu uptime %lu s\n", envGetLastLoadResult(), pid, armTicksToNs(armGetSystemTick()) / 1000000000); fclose(f); }
    }

    consoleInit(NULL);
    LOG("consoleInit ok");
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    LOG("pad ok");
    Result rc = net_init();
    LOG("sockets rc=0x%x", rc);
    chdir("sdmc:/");

    printf("Switch 2 sshd\n\n");
    consoleUpdate(NULL);
    if (!ssh_init(fp, sizeof(fp))) {
        LOG("ssh_init failed");
        goto wait;
    }
    LOG("host key loaded %s", fp);

    /* The plugin may have the port already; the app is still useful for `launch`. */
    if ((lfd = listen_on(port)) < 0) lfd = listen_on(++port);
    if (lfd < 0) {
        printf("Cannot listen on port %d or %d\n", PORT, port);
        goto wait;
    }
    LOG("listening on port %d", port);

    u32 ip = 0;
    if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
        nifmGetCurrentIpAddress(&ip);
        nifmExit();
    }
    struct in_addr ia = { .s_addr = ip };
    LOG("ip=%s", inet_ntoa(ia));
    printf("Listening on %s:%d\n", inet_ntoa(ia), port);
    if (port != PORT) printf("(port %d is taken, probably by the sshd plugin)\n", PORT);
    printf("Host key %s\n", fp);
    if (access(AUTH_KEYS, R_OK))
        printf("\nNo %s yet:\nadd your public key there, or nobody can log in.\n", AUTH_KEYS);
    printf("\nPress + to exit.\n\n");

    LOG("main loop");
wait:
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        if (lfd >= 0) {
            struct pollfd p = { .fd = lfd, .events = POLLIN };
            if (!g_launch && poll(&p, 1, 50) > 0) accept_one(lfd);
            reap(false);
            pad_idle(false);
            if (g_launch) {                        // leave once the requesting session has closed
                bool busy = false;
                for (int i = 0; i < MAX_SESSIONS; i++) busy |= slots[i].used;
                if (!busy) break;
                svcSleepThread(50000000);
            }
        } else {
            svcSleepThread(50000000);
        }
        consoleUpdate(NULL);
    }

    running = false;
    if (lfd >= 0) close(lfd);
    reap(true);
    pad_idle(true);
    if (g_ctx) wolfSSH_CTX_free(g_ctx);
    wolfSSH_Cleanup();
    socketExit();
    consoleExit(NULL);
    if (g_launch && envHasNextLoad()) envSetNextLoad(g_next_path, g_next_argv);
    return 0;
}

#endif
