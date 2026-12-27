// USB link: live log, statistics and file transfer to a PC while the game runs (2026-12-20).
//
// The console has no serial port a homebrew can reach; what it has is usb:ds, a bulk USB interface the process opens
// itself (libnx usbComms: the console enumerates as 057E:3000 "libnx usbComms", WinUSB driver via Zadig on the PC,
// switch/tools/usblink.py on the other end). While the MTP responder (DBI) is not running, the cable to the PC is ours.
//
//  - stdout is replaced by a ring device: printf only copies into a 2 MB ring (no SD write on the printing thread: a
//    1 KB stdout chunk was an fsFileWrite of several ms on the render or main thread). A flusher thread writes the ring
//    to sdmc:/lswtcs/stdout.log every 100 ms (fsync every 5 s) and the USB writer streams it to the PC, so the log is
//    live and a freeze shows the lines that never reached the SD;
//  - a statistics line every second (gl_backend.cpp lsw_stats_line): fps, replay and guest-wait time, program queue,
//    caches, heap, lock waits, render thread state;
//  - commands from the PC: hello, ping, stat, flush, shot, resdump, report [level], threads, set NAME=VALUE (live env,
//    flags cached at first use still need a relaunch), env, ls [dir], get <file>, put <file> <size> <crc32> (+ DATA
//    frames; an existing file is renamed to <name>_prev_usb<time><ext> like mtp.ps1 does, nothing is deleted).
//    `restart` relaunches the title through the system (appletRestartProgram): forwarder -> hbl -> the pushed
//    lswtcs.nro, so a build goes from the PC to running in about a minute with nobody touching the console.
//
// Framing, both directions: 16-byte header {u32 magic 'LSWU', u32 type, u32 len, u32 aux} as one USB transfer, then
// `len` payload bytes as a second transfer. The receiver always reads exact sizes. Payloads this side sends are never a
// multiple of 512 bytes (split when they would be), so a host that joins mid-stream resynchronises on the next header.
// LSWTCS_USBLINK=0 turns the link off (the tee stays: it costs nothing).
#include <switch.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef LSW_DATA_DIR
#define LSW_DATA_DIR "sdmc:/lswtcs"
#endif

extern "C" int lsw_stats_line(char* buf, int cap);          // gl_backend.cpp
extern "C" void lsw_trigger_note(const char* name);
extern "C" int lsw_fstat_line(char* buf, int cap, int reset); // gl_backend.cpp: frame-time histogram since the last reset
extern "C" void lsw_pad_inject(uint64_t buttons, int lx, int ly, int rx, int ry, int sticks, uint64_t ms);   // win32_switch.cpp
extern "C" void lsw_thread_table_print(void);                // platform_switch.cpp
extern "C" void lsw_thread_cpu_table_print(void);            // platform_switch.cpp: cpu per host thread
void lsw_nxmem_report(const char* why, int level);           // gl_backend.cpp

namespace {

constexpr uint32_t kMagic = 0x5557534Cu;   // "LSWU"
enum : uint32_t { T_CMD = 1, T_DATA = 2, T_LOG = 10, T_STAT = 11, T_RESP = 12, T_FILE_INFO = 13, T_FILE_DATA = 14, T_FILE_END = 15 };
struct Hdr { uint32_t magic, type, len, aux; };
constexpr size_t kRing = 2u << 20, kChunk = 65535 /* never a multiple of 512 */, kRxCap = 1 << 20;

// ---- log ring (producer: any thread inside the stdout device; consumers: the SD flusher and the USB writer) ------
char g_ring[kRing];
uint64_t g_ring_head = 0;                       // monotonically increasing byte positions
uint64_t g_tail_sd = 0, g_tail_usb = 0;         // what each consumer has taken
std::mutex g_ring_mtx;
std::atomic<uint64_t> g_ring_dropped{0};        // bytes the USB stream missed (no PC reading)
std::atomic<uint64_t> g_ring_lost_sd{0};        // bytes the SD file missed (2 MB of unflushed log: should stay 0)

void ring_push(const char* p, size_t n) {
    std::lock_guard<std::mutex> lk(g_ring_mtx);
    if (n > kRing) { p += n - kRing; n = kRing; }
    for (size_t i = 0; i < n; ++i) g_ring[(g_ring_head + i) % kRing] = p[i];
    g_ring_head += n;
    if (g_ring_head - g_tail_usb > kRing) { g_ring_dropped += (g_ring_head - g_tail_usb) - kRing; g_tail_usb = g_ring_head - kRing; }
    if (g_ring_head - g_tail_sd > kRing) { g_ring_lost_sd += (g_ring_head - g_tail_sd) - kRing; g_tail_sd = g_ring_head - kRing; }
}
// `grep <text>`: how many times the text occurs in what the ring still holds (the last 2 MB of the log, i.e. the
// whole boot for a long while). Macros wait on it (usblink.py `waitlog`) instead of on fixed delays.
unsigned ring_count(const char* needle) {
    std::lock_guard<std::mutex> lk(g_ring_mtx);
    const size_t nl = strlen(needle);
    const uint64_t start = g_ring_head > kRing ? g_ring_head - kRing : 0;
    unsigned hits = 0;
    if (!nl) return 0;
    for (uint64_t p = start; p + nl <= g_ring_head; ++p) {
        size_t i = 0;
        while (i < nl && g_ring[(p + i) % kRing] == needle[i]) ++i;
        if (i == nl) { ++hits; p += nl - 1; }
    }
    return hits;
}
size_t ring_pop(uint64_t& tail, char* out, size_t cap) {
    std::lock_guard<std::mutex> lk(g_ring_mtx);
    size_t n = size_t(g_ring_head - tail);
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; ++i) out[i] = g_ring[(tail + i) % kRing];
    tail += n;
    return n;
}

// ---- stdout device: ring only --------------------------------------------------------------------------------
int g_sd_fd = -1;
int tee_open(struct _reent*, void*, const char*, int, int) { return 0; }
int tee_close(struct _reent*, void*) { return 0; }
ssize_t tee_write(struct _reent*, void*, const char* p, size_t n) {
    ring_push(p, n);
    return ssize_t(n);
}
devoptab_t g_tee_dev;

// SD flusher: everything the ring holds for the SD, in 64 KB writes. Serialised: the flusher thread, log_sync (USB
// get/ls), the crash handler and exit all call it.
std::mutex g_sd_mtx;
char g_sd_buf[65536];
void sd_drain() {
    if (g_sd_fd < 0) return;
    std::lock_guard<std::mutex> lk(g_sd_mtx);
    for (;;) {
        const size_t n = ring_pop(g_tail_sd, g_sd_buf, sizeof g_sd_buf);
        if (!n) break;
        size_t done = 0;
        while (done < n) {
            const ssize_t w = write(g_sd_fd, g_sd_buf + done, n - done);
            if (w <= 0) return;
            done += size_t(w);
        }
    }
}

// ---- USB ---------------------------------------------------------------------------------------------------------
std::atomic<bool> g_usb_ok{false};
std::mutex g_tx_mtx;   // one frame (header + payload) at a time
uint8_t* g_rx = nullptr;   // payload buffer, page aligned
uint8_t* g_tx = nullptr;        // log chunk buffer (writer thread), page aligned
uint8_t* g_tx_file = nullptr;   // file chunk buffer (reader thread): the two threads never share a buffer
uint64_t g_t0 = 0;

std::atomic<uint32_t> g_tx_err{0}, g_rx_err{0};   // short / failed transfers (hello reports them)
bool send_frame(uint32_t type, const void* payload, uint32_t len, uint32_t aux = 0) {
    std::lock_guard<std::mutex> lk(g_tx_mtx);
    Hdr h{kMagic, type, len, aux};
    if (usbCommsWrite(&h, sizeof h) != sizeof h) { ++g_tx_err; return false; }
    if (len && usbCommsWrite(payload, len) != len) { ++g_tx_err; return false; }
    return true;
}
// Payload never a multiple of 512 bytes: a host reading with an oversized buffer after a restart would otherwise get
// this payload and the next header in one transfer.
bool send_data(uint32_t type, const uint8_t* p, uint32_t len, uint32_t aux = 0) {
    if (len && (len % 512) == 0) return send_frame(type, p, len - 1, aux) && send_frame(type, p + len - 1, 1, aux);
    return send_frame(type, p, len, aux);
}
bool resp(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
bool resp(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return false;
    if (n >= int(sizeof buf)) n = int(sizeof buf) - 1;
    return send_data(T_RESP, (const uint8_t*)buf, uint32_t(n));
}

// CRC-32 (IEEE, same as Python's zlib.crc32) for file transfers.
uint32_t g_crc_tab[256];
void crc_init() {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        g_crc_tab[i] = c;
    }
}
uint32_t crc_update(uint32_t crc, const uint8_t* p, size_t n) {
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = g_crc_tab[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

bool safe_name(const char* n) {
    if (!n || !*n || strstr(n, "..") || n[0] == '/' || strchr(n, ':')) return false;
    return true;
}

// put: state of the file being received (DATA frames follow the command on the same reader thread).
struct Put { FILE* f = nullptr; char name[256]; uint64_t size = 0, got = 0; uint32_t want_crc = 0, crc = 0; } g_put;

void put_finish() {
    fclose(g_put.f);
    g_put.f = nullptr;
    char part[300];
    snprintf(part, sizeof part, "%s.part", g_put.name);
    if (g_put.crc != g_put.want_crc) {
        resp("put %s: CRC mismatch (got %08X, want %08X), kept as %s", g_put.name, g_put.crc, g_put.want_crc, part);
        return;
    }
    struct stat st;
    if (stat(g_put.name, &st) == 0) {   // keep the old file like mtp.ps1: <name>_prev_usb<time><ext>; never delete
        char prev[320];
        const char* dot = strrchr(g_put.name, '.');
        const size_t stem = dot ? size_t(dot - g_put.name) : strlen(g_put.name);
        const uint64_t t = armTicksToNs(armGetSystemTick()) / 1000000ull;
        snprintf(prev, sizeof prev, "%.*s_prev_usb%llu%s", int(stem), g_put.name, (unsigned long long)t, dot ? dot : "");
        if (rename(g_put.name, prev) != 0) { resp("put %s: cannot rename the old file (errno %d), kept as %s", g_put.name, errno, part); return; }
        printf("[USB] %s -> %s\n", g_put.name, prev);
    }
    if (rename(part, g_put.name) != 0) { resp("put %s: rename failed (errno %d), kept as %s", g_put.name, errno, part); return; }
    printf("[USB] put %s: %llu bytes, CRC %08X ok\n", g_put.name, (unsigned long long)g_put.size, g_put.crc);
    fflush(stdout);
    resp("put %s: ok, %llu bytes, CRC %08X", g_put.name, (unsigned long long)g_put.size, g_put.crc);
}

// Everything printed so far onto the SD, directory entry included: without the fsync a second handle, and a listing,
// sees stdout.log as 0 bytes until the game exits (and a power loss keeps it that way).
void log_sync() {
    fflush(stdout);
    sd_drain();
    if (g_sd_fd >= 0) fsync(g_sd_fd);
}

// stdout.log is open for writing (the flusher's handle) and Horizon's FS refuses a second handle on it (errno 5):
// serve it from the write handle itself, offset restored afterwards, with the flusher held off meanwhile.
void get_live_log() {
    log_sync();
    std::lock_guard<std::mutex> lk(g_sd_mtx);
    const off_t end = lseek(g_sd_fd, 0, SEEK_CUR);
    char info[64];
    int n = snprintf(info, sizeof info, "stdout.log %lld", (long long)end);
    send_data(T_FILE_INFO, (const uint8_t*)info, uint32_t(n));
    lseek(g_sd_fd, 0, SEEK_SET);
    uint32_t crc = 0;
    off_t left = end;
    while (left > 0) {
        const ssize_t r = read(g_sd_fd, g_tx_file, size_t(left < off_t(kChunk) ? left : off_t(kChunk)));
        if (r <= 0) break;
        crc = crc_update(crc, g_tx_file, size_t(r));
        if (!send_data(T_FILE_DATA, g_tx_file, uint32_t(r))) break;
        left -= r;
    }
    lseek(g_sd_fd, end, SEEK_SET);
    n = snprintf(info, sizeof info, "%08X", crc);
    send_data(T_FILE_END, (const uint8_t*)info, uint32_t(n));
}

// trace.log is the RAM trace (dbg_ram, LSWTCS_TRACE=1) whose flusher keeps the file open: serve the buffer itself.
extern "C" size_t lsw_dbg_ram_len();
extern "C" size_t lsw_dbg_ram_read(size_t off, char* out, size_t cap);
void get_trace() {
    const size_t len = lsw_dbg_ram_len();
    if (!len) { resp("get trace.log: the RAM trace is off (env LSWTCS_TRACE=1)"); return; }
    char info[64];
    int n = snprintf(info, sizeof info, "trace.log %zu", len);
    send_data(T_FILE_INFO, (const uint8_t*)info, uint32_t(n));
    uint32_t crc = 0;
    for (size_t off = 0; off < len;) {
        const size_t r = lsw_dbg_ram_read(off, (char*)g_tx_file, len - off < kChunk ? len - off : kChunk);
        if (!r) break;
        crc = crc_update(crc, g_tx_file, r);
        if (!send_data(T_FILE_DATA, g_tx_file, uint32_t(r))) break;
        off += r;
    }
    n = snprintf(info, sizeof info, "%08X", crc);
    send_data(T_FILE_END, (const uint8_t*)info, uint32_t(n));
}

void cmd_get(const char* name) {
    if (!safe_name(name)) { resp("get: bad name"); return; }
    if (!strcmp(name, "stdout.log") && g_sd_fd >= 0) { get_live_log(); return; }
    if (!strcmp(name, "trace.log")) { get_trace(); return; }
    FILE* f = fopen(name, "rb");
    if (!f) { resp("get %s: cannot open (errno %d)", name, errno); send_frame(T_FILE_END, nullptr, 0, 1); return; }
    struct stat st{};
    stat(name, &st);
    char info[400];
    const int n = snprintf(info, sizeof info, "%s %llu", name, (unsigned long long)st.st_size);
    send_data(T_FILE_INFO, (const uint8_t*)info, uint32_t(n));
    uint32_t crc = 0;
    for (;;) {
        const size_t r = fread(g_tx_file, 1, kChunk, f);
        if (!r) break;
        crc = crc_update(crc, g_tx_file, r);
        if (!send_data(T_FILE_DATA, g_tx_file, uint32_t(r))) break;
    }
    fclose(f);
    const int m = snprintf(info, sizeof info, "%08X", crc);
    send_data(T_FILE_END, (const uint8_t*)info, uint32_t(m));
}

void cmd_ls(const char* dir) {
    if (!dir || !*dir) dir = ".";
    if (strcmp(dir, ".") != 0 && !safe_name(dir)) { resp("ls: bad name"); return; }
    DIR* d = opendir(dir);
    if (!d) { resp("ls %s: cannot open (errno %d)", dir, errno); return; }
    std::string out;
    while (dirent* de = readdir(d)) {
        char path[600];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        struct stat st{};
        stat(path, &st);
        char line[400];
        snprintf(line, sizeof line, "%12llu  %s%s\n", (unsigned long long)st.st_size, de->d_name, S_ISDIR(st.st_mode) ? "/" : "");
        out += line;
        if (out.size() > 60000) { out += "... (truncated)\n"; break; }
    }
    closedir(d);
    send_data(T_RESP, (const uint8_t*)out.data(), uint32_t(out.size()));
}

// rmold list | rmold delete: old game builds in the game's own folder, i.e. plain files named lswtcs_<something>.nro
// (what a push renames the previous build to). lswtcs.nro itself and every other file never match. The only command
// here that deletes; run it only when the user asks for it.
void cmd_rmold(const char* mode) {
    const bool del = mode && !strcmp(mode, "delete");
    if (!del && (!mode || strcmp(mode, "list") != 0)) { resp("usage: rmold list | rmold delete"); return; }
    std::vector<std::string> names;
    DIR* d = opendir(".");
    if (!d) { resp("rmold: cannot open the folder (errno %d)", errno); return; }
    while (dirent* de = readdir(d)) {
        const size_t n = strlen(de->d_name);
        if (n > 11 && !strncmp(de->d_name, "lswtcs_", 7) && !strcmp(de->d_name + n - 4, ".nro")) names.push_back(de->d_name);
    }
    closedir(d);
    unsigned count = 0, failed = 0;
    unsigned long long bytes = 0;
    std::string out;
    for (const std::string& n : names) {
        struct stat st{};
        if (stat(n.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        const bool ok = !del || unlink(n.c_str()) == 0;
        if (ok) { ++count; bytes += (unsigned long long)st.st_size; } else ++failed;
        out += ok ? (del ? "deleted " : "old build ") : "FAILED ";
        out += n + "\n";
    }
    char line[160];
    snprintf(line, sizeof line, "rmold %s: %u files, %llu MB, %u failed\n", mode, count, bytes >> 20, failed);
    out += line;
    printf("[USB] %s", line);
    send_data(T_RESP, (const uint8_t*)out.data(), uint32_t(out.size()));
}

void send_stat() {
    char line[1024];
    const int n = lsw_stats_line(line, sizeof line);
    if (n > 0) send_data(T_STAT, (const uint8_t*)line, uint32_t(n));
}

// Profile-guided optimisation (switch/CMakeLists.txt LSW_GAME_PGO=generate): libgcov's dump entry points, absent
// in ordinary builds (weak).
extern "C" void __gcov_dump(void) __attribute__((weak));
extern "C" void __gcov_reset(void) __attribute__((weak));

void handle_cmd(char* line) {
    char* sp = strchr(line, ' ');
    char* arg = nullptr;
    if (sp) { *sp = 0; arg = sp + 1; while (*arg == ' ') ++arg; }
    if (!strcmp(line, "hello")) {
        struct stat st{};
        stat("lswtcs.nro", &st);
        resp("lswtcs usb link | nro on SD %llu bytes | usb_link.cpp built %s %s | up %llu s | log ring: USB missed %llu B, SD lost %llu B | usb errors tx %u rx %u",
             (unsigned long long)st.st_size, __DATE__, __TIME__, (unsigned long long)((armTicksToNs(armGetSystemTick()) - g_t0) / 1000000000ull),
             (unsigned long long)g_ring_dropped.load(), (unsigned long long)g_ring_lost_sd.load(), g_tx_err.load(), g_rx_err.load());
    } else if (!strcmp(line, "ping")) {
        resp("pong");
    } else if (!strcmp(line, "restart")) {
        // The system terminates this process and launches the title again: forwarder -> hbl -> the lswtcs.nro now on
        // the SD. No in-process teardown (threads, guest window, GPU) is needed, unlike hbl's own chain-load.
        // AppletType_Application only (title override / forwarder), firmware 5.0.0+.
        log_sync();
        resp("restarting: the title relaunches with the lswtcs.nro on the SD (%s)", "appletRestartProgram");
        svcSleepThread(200000000ll);   // let the reply leave
        const Result rc = appletRestartProgram(nullptr, 0);
        printf("[USB] appletRestartProgram returned 0x%X (the process should have been terminated before this)\n", rc);
        fflush(stdout);
        resp("restart failed: appletRestartProgram rc 0x%X (not an application applet, or firmware < 5.0.0)", rc);
    } else if (!strcmp(line, "stat")) {
        send_stat();
    } else if (!strcmp(line, "fstat")) {
        char b[4096];
        const int n = lsw_fstat_line(b, sizeof b, arg && !strcmp(arg, "reset"));
        send_data(T_RESP, (const uint8_t*)b, uint32_t(n));
    } else if (!strcmp(line, "pad")) {
        // pad clear | pad <buttonsHex> <lx> <ly> <rx> <ry> <ms>: HidNpadButton bits, sticks -32767..32767 (Switch axes,
        // y up; all four zero = leave the real sticks alone), held for ms then released by itself.
        if (!arg || !strcmp(arg, "clear")) { lsw_pad_inject(0, 0, 0, 0, 0, 0, 0); resp("pad cleared"); return; }
        unsigned long long bm = 0, ms = 0;
        int lx = 0, ly = 0, rx = 0, ry = 0;
        if (sscanf(arg, "%llx %d %d %d %d %llu", &bm, &lx, &ly, &rx, &ry, &ms) != 6) { resp("pad: <buttonsHex> <lx> <ly> <rx> <ry> <ms> | clear"); return; }
        lsw_pad_inject(bm, lx, ly, rx, ry, (lx || ly || rx || ry) ? 1 : 0, ms);
        resp("pad %llX L(%d,%d) R(%d,%d) for %llu ms", bm, lx, ly, rx, ry, ms);
    } else if (!strcmp(line, "flush")) {
        fflush(stdout);
        resp("flushed");
    } else if (!strcmp(line, "pgodump")) {   // pgodump [reset]: write the .gcda profiles now (instrumented builds)
        if (!__gcov_dump) { resp("pgodump: not an instrumented build (configure with -DLSW_GAME_PGO=generate)"); return; }
        const u64 t0 = armGetSystemTick();
        __gcov_dump();
        if (arg && !strcmp(arg, "reset") && __gcov_reset) __gcov_reset();
        const char* pre = getenv("GCOV_PREFIX");
        printf("[USB] pgodump: profiles written under %s\n", pre ? pre : "(object paths)");
        fflush(stdout);
        resp("pgodump: profiles written under %s in %llu ms%s", pre ? pre : "(object paths)",
             (unsigned long long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull), (arg && !strcmp(arg, "reset")) ? ", counters reset" : "");
    } else if (!strcmp(line, "shot") || !strcmp(line, "resdump")) {
        const char* trig = !strcmp(line, "shot") ? "shot_now" : "resdump_now";
        if (FILE* t = fopen(trig, "wb")) { fclose(t); lsw_trigger_note(trig); resp("%s requested (next replay)", line); }
        else resp("%s: cannot create %s", line, trig);
    } else if (!strcmp(line, "report")) {
        lsw_nxmem_report("usb", arg ? atoi(arg) : 1);
        fflush(stdout);
        resp("report written to the log");
    } else if (!strcmp(line, "threads")) {
        lsw_thread_table_print();
        lsw_thread_cpu_table_print();
        fflush(stdout);
        resp("thread table written to the log ([NX] thread #n and [THREADS] cpu per thread since the previous call)");
    } else if (!strcmp(line, "set")) {
        char* eq = arg ? strchr(arg, '=') : nullptr;
        if (!eq) { resp("set: NAME=VALUE"); return; }
        *eq = 0;
        setenv(arg, eq + 1, 1);
        printf("[USB] set %s=%s (live; flags cached at first use need a relaunch)\n", arg, eq + 1);
        resp("set %s=%s", arg, eq + 1);
    } else if (!strcmp(line, "env")) {
        cmd_get("env.txt");
    } else if (!strcmp(line, "ls")) {
        log_sync();
        cmd_ls(arg);
    } else if (!strcmp(line, "rmold")) {
        cmd_rmold(arg);
    } else if (!strcmp(line, "touch")) {   // trigger files (sampleprof_reset, shot_now ...)
        if (!arg || !safe_name(arg)) { resp("touch: bad name"); }
        else if (FILE* t = fopen(arg, "wb")) { fclose(t); lsw_trigger_note(arg); resp("touch %s: ok", arg); }
        else resp("touch %s: failed (errno %d)", arg, errno);
    } else if (!strcmp(line, "grep")) {
        resp("grep: %u", arg ? ring_count(arg) : 0u);
    } else if (!strcmp(line, "get")) {
        cmd_get(arg ? arg : "");
    } else if (!strcmp(line, "put")) {
        char name[256] = {};
        unsigned long long size = 0;
        unsigned crc = 0;
        if (!arg || sscanf(arg, "%255s %llu %x", name, &size, &crc) != 3 || !safe_name(name)) { resp("put: <name> <size> <crc32hex>"); return; }
        if (g_put.f) { fclose(g_put.f); g_put.f = nullptr; }
        char part[300];
        snprintf(part, sizeof part, "%s.part", name);
        g_put.f = fopen(part, "wb");
        if (!g_put.f) { resp("put %s: cannot create %s (errno %d)", name, part, errno); return; }
        snprintf(g_put.name, sizeof g_put.name, "%s", name);
        g_put.size = size; g_put.got = 0; g_put.want_crc = crc; g_put.crc = 0;
        printf("[USB] put %s: receiving %llu bytes\n", name, size);
        fflush(stdout);
        if (size == 0) { put_finish(); return; }
        resp("ready");
    } else {
        resp("unknown command '%s' (hello ping restart stat fstat [reset] pad ... flush shot resdump report [n] threads set K=V env ls [dir] get <f> put <f> <size> <crc>)", line);
    }
}

void handle_data(const uint8_t* p, uint32_t n) {
    if (!g_put.f) return;   // stray data: no transfer open
    if (n) {
        if (fwrite(p, 1, n, g_put.f) != n) {
            resp("put %s: write failed at %llu (errno %d)", g_put.name, (unsigned long long)g_put.got, errno);
            fclose(g_put.f); g_put.f = nullptr;
            return;
        }
        g_put.crc = crc_update(g_put.crc, p, n);
        g_put.got += n;
    }
    if (g_put.got >= g_put.size) put_finish();
}

void pin(int core, int prio) {
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
}

// Core 1 below the render thread (0x2C): it blocks on vsync and GPU waits often enough, and nothing here is urgent.
Handle g_link_threads[3];   // reader, writer, SD flusher (watchdog thread dump)
void reader_main() {
    g_link_threads[0] = threadGetCurHandle();
    pin(1, 0x2D);
    Hdr h;
    int idle = 0;
    for (;;) {
        const size_t n = usbCommsRead(&h, sizeof h);
        if (n != sizeof h || h.magic != kMagic) {
            if (n) ++g_rx_err;
            if (n == 0 && ++idle > 2) svcSleepThread(100000000ll);   // not connected or an error: do not spin
            continue;
        }
        idle = 0;
        if (h.len > kRxCap) { printf("[USB] frame too large (%u B), dropping the link's input\n", h.len); continue; }
        if (h.len && usbCommsRead(g_rx, h.len) != h.len) { ++g_rx_err; continue; }
        if (h.type == T_CMD) {
            g_rx[h.len] = 0;
            handle_cmd((char*)g_rx);
        } else if (h.type == T_DATA) {
            handle_data(g_rx, h.len);
        }
    }
}

// Writer: log chunks as they come, a stats line every second. Both block while no PC is reading; the log's
// directory entry is synced from here only while a PC is attached, and from sync_main regardless.
void writer_main() {
    g_link_threads[1] = threadGetCurHandle();
    pin(1, 0x2D);
    uint64_t last_stat = 0;
    for (;;) {
        const size_t n = ring_pop(g_tail_usb, (char*)g_tx, kChunk);
        if (n) send_data(T_LOG, g_tx, uint32_t(n));
        const uint64_t now = armTicksToNs(armGetSystemTick());
        if (now - last_stat >= 1000000000ull) { last_stat = now; send_stat(); }
        if (!n) svcSleepThread(50000000ll);
    }
}
// SD flusher: the ring to the file every 100 ms, stdout's own buffer and the directory entry every 5 s. On core 2, not
// core 1: a render thread stuck in a loop starves everything below it on core 1 (2026-12-20 freeze: USB and SD log both
// silent), and the log is what tells what happened.
void sync_main() {
    g_link_threads[2] = threadGetCurHandle();
    // LSWTCS_LINKSYNC_CORE: A/B for the CP thread's late wake-ups (core 2, 2026-12-22): the SD writes from here are the
    // 4-11 ms IPCs seen completing on core 2 ([CPTRACE] Q) while the CP's 250 us sleeps came back 1-6 ms late.
    { const char* e = getenv("LSWTCS_LINKSYNC_CORE"); pin(e ? int(strtol(e, nullptr, 0)) : 2, 0x2D); }
    int tick = 0;
    for (;;) {
        svcSleepThread(100000000ll);
        if (++tick % 50 == 0) log_sync();
        else sd_drain();
    }
}

// Trigger files (shot_now, ...): only this thread asks the SD card whether they exist, once a second. The render and CP
// threads used to stat / open them themselves, and a card that was busy (every 15-40 s an answer takes 50-65 ms, usually
// behind the log's own write) held a frame: 67-74 ms hitches in the hub (2026-12-26). The flag is a hint: the reader still
// opens the file itself. LSWTCS_TRIGWATCH=0: every reader asks the card as before.
constexpr const char* kTriggers[] = {"shot_now", "resdump_now", "imlog_now", "ucfind_now", "memscan_now", "pktwin_now", "cbpad",
                                     "cptrace", "press_now"};
constexpr int kNumTriggers = int(sizeof kTriggers / sizeof kTriggers[0]);
std::atomic<bool> g_trigger[kNumTriggers];
bool trigwatch_on() { static const bool on = [] { const char* e = getenv("LSWTCS_TRIGWATCH"); return !(e && e[0] == '0'); }(); return on; }
void trigger_main() {
    pin(2, 0x2D);   // as the SD flusher
    for (;;) {
        for (int i = 0; i < kNumTriggers; ++i) {
            struct stat st;
            if (!g_trigger[i].load(std::memory_order_relaxed) && stat(kTriggers[i], &st) == 0) g_trigger[i].store(true, std::memory_order_release);
        }
        svcSleepThread(1000000000ll);
    }
}

}  // namespace

// 1: the trigger file `name` may exist (the caller checks and removes it); clears the hint.
extern "C" int lsw_trigger_hint(const char* name) {
    if (!trigwatch_on()) return 1;
    for (int i = 0; i < kNumTriggers; ++i) if (!strcmp(name, kTriggers[i])) return g_trigger[i].load(std::memory_order_relaxed) && g_trigger[i].exchange(false);
    return 1;   // not in the list: ask the card
}
// The program itself has just created `name`: no need to wait for the watcher.
extern "C" void lsw_trigger_note(const char* name) {
    for (int i = 0; i < kNumTriggers; ++i) if (!strcmp(name, kTriggers[i])) g_trigger[i].store(true, std::memory_order_release);
}

// env.txt is applied after the tee exists: peek at it for LSWTCS_SDLOG=0 (same directory as the log file).
static bool sdlog_off(const char* sd_path) {
    if (const char* e = getenv("LSWTCS_SDLOG")) return e[0] == '0';
    std::string env(sd_path);
    const size_t slash = env.rfind('/');
    env = (slash == std::string::npos ? std::string() : env.substr(0, slash + 1)) + "env.txt";
    FILE* f = fopen(env.c_str(), "rb");
    if (!f) return false;
    char line[256]; bool off = false;
    while (fgets(line, sizeof line, f)) if (!strncmp(line, "LSWTCS_SDLOG=0", 14)) { off = true; break; }
    fclose(f);
    return off;
}

// Called instead of freopen(stdout.log): stdout -> the SD file + the USB ring. Returns stdout.
extern "C" FILE* lsw_usblink_stdout_tee(const char* sd_path) {
    // LSWTCS_SDLOG=0 (A/B, 2026-12-22): no SD copy of the log at all, only the USB ring. The flusher's 64 KB writes
    // normally take 4-15 ms, but every 30-40 s one takes 55-68 ms ([NXSVC] worst thr#2 fsFileWrite), the period of
    // the one 100-150 ms frame per hub walk. The tee is created before env.txt is applied, so sdlog_off() peeks at it.
    g_sd_fd = -1;
    if (!sdlog_off(sd_path)) g_sd_fd = open(sd_path, O_RDWR | O_CREAT | O_TRUNC, 0666);   // RDWR: `get stdout.log` reads through this handle
    memset(&g_tee_dev, 0, sizeof g_tee_dev);
    g_tee_dev.name = "usbtee";
    g_tee_dev.structSize = sizeof(int);
    g_tee_dev.open_r = tee_open;
    g_tee_dev.close_r = tee_close;
    g_tee_dev.write_r = tee_write;
    if (AddDevice(&g_tee_dev) < 0) return freopen(sd_path, "w", stdout);   // no tee: the plain file as before
    return freopen("usbtee:/stdout.log", "w", stdout);
}

extern "C" uint32_t lsw_usblink_thread_handle(int i) { return (i >= 0 && i < 3) ? g_link_threads[i] : 0; }

// Crash handler / exit: whatever the ring still holds goes to the SD now.
extern "C" void lsw_usblink_flush_sd() { log_sync(); }

extern "C" void lsw_usblink_start() {
    std::thread(sync_main).detach();
    if (trigwatch_on()) std::thread(trigger_main).detach();
    const char* e = getenv("LSWTCS_USBLINK");
    if (e && e[0] == '0') { printf("[USB] link off (LSWTCS_USBLINK=0)\n"); return; }
    g_t0 = armTicksToNs(armGetSystemTick());
    crc_init();
    g_rx = (uint8_t*)aligned_alloc(0x1000, kRxCap + 0x1000);
    g_tx = (uint8_t*)aligned_alloc(0x1000, 0x10000);
    g_tx_file = (uint8_t*)aligned_alloc(0x1000, 0x10000);
    const Result rc = usbCommsInitialize();
    if (R_FAILED(rc)) { printf("[USB] usbCommsInitialize failed (0x%X): no live link this session\n", rc); return; }
    g_usb_ok = true;
    printf("[USB] link ready: 057E:3000 bulk, log ring %zu KB, stats every second (switch/tools/usblink.py)\n", kRing / 1024);
    fflush(stdout);
    std::thread(reader_main).detach();
    std::thread(writer_main).detach();
}
