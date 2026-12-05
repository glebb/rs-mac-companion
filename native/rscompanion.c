// rscompanion (prototype): in-game dylib that reports Rocksmith 2014 tone changes in real time,
// with no pre-built index and no special permissions.
//
// 1. Song: the libc file calls are interposed (dyld __interpose) to see which .psarc archives the
//    game opens and where it reads. When the game reads an arrangement's .sng entry, a worker
//    thread opens the same archive itself (rsfile.c) and reads every arrangement of that song:
//    manifest (song, artist, tone slots, tone tags) and tone changes. In RS Re-ARMed, which loads
//    the library from its mods folder by dlopen, a hook on the game's own file open sees the .sng
//    instead, and the archive is the one the game has open with that entry (rc_init; before RS
//    Re-ARMed 1.15 the game image's import slots, pointed at the file calls, saw the reads too).
// 2. Arrangement: the selected one's description object exists twice in memory (the game keeps
//    a working copy); found by its type pointer (game_profile.json's arrangement_vtable), and
//    only names of the song just loaded count.
// 3. Song timer: a double that advances 1 s per second while the song plays. Candidates are
//    found by rate; the game's play record ("Play_<SongKey>" with the song position) picks the
//    one equal to the position, once per song (also checking a timer kept from earlier songs),
//    or, before that, the game's tone banner ("<Song> - <Tone tags>") at a tone change picks the
//    one whose value matches the song file's change time.
// 4. Tone: the slot active at timer + lead time (rscompanion.json, default 100 ms) per the
//    song's timeline, checked 20 times a second.
// 5. Events go to the companion app over a Unix datagram socket (see the events section).
//
// Memory is read in place (mach_vm_read_overwrite on our own task, so a page freed meanwhile is
// an error, not a crash). Scans skip our own memory (tagged buffers, our image, thread stacks),
// so they never find copies of what they look for. The game's code is never touched.
//
// Logs to ~/Library/Application Support/rs-mac-companion/rscompanion.log; tone events are lines
// starting with "EVENT " followed by JSON, like rstone.py's output.
// What it shares with the RockNRoller library (songs, tone timelines, events, settings): rscore.c.
// Runs in the Steam game (x86_64 under Rosetta) and in RS Re-ARMed, the native arm64 port, which
// maps the original x86_64 image's bytes as data: same objects, same addresses plus its rc_slide.
// Also in RS Re-ARMed Learn & Play, the Windows game recompiled (32-bit guest): there the song and
// arrangement come from the .sng the game opens (a hook), and only the timer, play record and
// banners are searched for, in its guest memory (see "RS Re-ARMed's mod interface" below).
// Build: see build.sh (a universal library: x86_64 and arm64).
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "rscore.h"

// Values tied to this Rocksmith build (unslid addresses in its x86_64 image); see
// game_profile.json and docs/when-the-game-updates.md.
#define IMAGE_BASE 0x100000000ULL
#define ARRANGEMENT_VTABLE 0x1017F8C20ULL
#define ARR_NAME 0x18
#define PLAY_POS 0x20    // play record: position, float seconds
#define PLAY_MS 0x24     // play record: position, int32 milliseconds
// Note statistics (game-memory.md section 8): Learn a Song and Score Attack objects, alive while a
// song is played. Offsets as in game_profile.json.
#define NOTE_STATS_VTABLE 0x1017F92C0ULL
#define NOTE_STATS_MARKER 0xC           // int32 111000
#define SCORE_ATTACK_VTABLE 0x10180A388ULL
// The same objects in Learn & Play (game-memory.md section 14): guest type pointers (4 bytes, as
// stored), the marker at +0x8 and RockSniffer's Windows layout.
#define LP_NOTE_STATS_VTABLE 0x01D21048u
#define LP_SCORE_ATTACK_VTABLE 0x01D21208u

// ================================================================ RS Re-ARMed's mod interface
//
// RS Re-ARMed runs mods from its mods folder in both its editions. Learn & Play (the Windows game,
// a 32-bit guest: tools/ws7/recomp/runtime/rc_mod.h in its source) loads only a library that defines
// rc_mod_abi. Its runtime's functions are looked up when the library starts, so the same library
// still loads in the Steam game, which has none of them. A hook sees the Mac's call on every target:
// the arguments in the SysV registers, guest pointers already turned into host pointers.
__attribute__((weak, used, visibility("default"))) const int rc_mod_abi = 1;
typedef struct { uint64_t r[16]; } rc_regs;  // the start of RS Re-ARMed's rc_ctx: rax rcx rdx rbx rsp rbp rsi rdi ...
typedef int (*rc_pre_fn)(rc_regs *c, void *user);
#define RC_ARG0(c) ((c)->r[7])  // rdi
#define RC_ARG1(c) ((c)->r[6])  // rsi

// Learn & Play: the game's memory is the 4 GB guest window at rc_slide, pointers in it are 4 bytes,
// and its file calls can't be interposed. The game's FrontEnd_OpenFile shows which arrangement it
// opens (data\songs\bin\generic\<arrangement>.sng) when a song is started.
static int g_lp;
static uint64_t g_scan_lo = 0, g_scan_hi = UINT64_MAX;  // what scans cover: on Learn & Play, the guest window
static char g_lp_game_dir[1024];

#define OUR_TAG 250      // VM tag of our own buffers (application-specific tags are 240..255)
#define CHUNK (1 << 20)

// The song most recently loaded by the game, replaced by the worker; readers copy what they
// need under g_state_lock.
static song *g_song;
static unsigned g_song_gen;         // +1 per song load
static double g_song_loaded_at;

// ================================================================ file interposing

#define MAX_FDS 4096
static char *g_fd_path[MAX_FDS];
static pthread_mutex_t g_fd_lock = PTHREAD_MUTEX_INITIALIZER;

// The game loads any file in dlc/ with ".psarc" in its name, also "x_m.psarc.backup" (left by
// song tools); with two copies of a pack it may read a song from either.
static int is_archive(const char *path) {
    const char *name = strrchr(path, '/');
    return strstr(name ? name + 1 : path, ".psarc") != NULL;
}

static void track_open(const char *path, int fd) {
    if (!path || fd < 0 || fd >= MAX_FDS || !is_archive(path)) return;
    char *copy = strdup(path);
    pthread_mutex_lock(&g_fd_lock);
    free(g_fd_path[fd]);
    g_fd_path[fd] = copy;
    pthread_mutex_unlock(&g_fd_lock);
}

static void track_close(int fd) {
    if (fd < 0 || fd >= MAX_FDS || !g_fd_path[fd]) return;
    pthread_mutex_lock(&g_fd_lock);
    free(g_fd_path[fd]);
    g_fd_path[fd] = NULL;
    pthread_mutex_unlock(&g_fd_lock);
}

typedef struct { char *path; long long off; } read_event;
#define QUEUE 1024
static read_event g_q[QUEUE];
static unsigned g_qhead, g_qtail, g_dropped;
static pthread_mutex_t g_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_q_cond = PTHREAD_COND_INITIALIZER;

static void note_read(int fd, long long off) {
    // Offset 0 is the header + table of contents; the game reads it for every archive.
    if (off <= 0 || fd < 0 || fd >= MAX_FDS || !g_fd_path[fd]) return;
    pthread_mutex_lock(&g_fd_lock);
    char *path = g_fd_path[fd] ? strdup(g_fd_path[fd]) : NULL;
    pthread_mutex_unlock(&g_fd_lock);
    if (!path) return;
    pthread_mutex_lock(&g_q_lock);
    if (g_qtail - g_qhead < QUEUE) {
        g_q[g_qtail++ % QUEUE] = (read_event){path, off};
        pthread_cond_signal(&g_q_cond);
        path = NULL;
    } else {
        g_dropped++;
    }
    pthread_mutex_unlock(&g_q_lock);
    free(path);
}

static int my_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    int fd = open(path, flags, mode);
    track_open(path, fd);
    return fd;
}

static int my_openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    int fd = openat(dirfd, path, flags, mode);
    track_open(path, fd);
    return fd;
}

static FILE *my_fopen(const char *path, const char *mode) {
    FILE *f = fopen(path, mode);
    if (f) track_open(path, fileno(f));
    return f;
}

static int my_close(int fd) {
    track_close(fd);
    return close(fd);
}

static int my_fclose(FILE *f) {
    if (f) track_close(fileno(f));
    return fclose(f);
}

static size_t my_fread(void *buf, size_t size, size_t n, FILE *f) {
    int fd = f ? fileno(f) : -1;
    if (fd < 0 || fd >= MAX_FDS || !g_fd_path[fd]) return fread(buf, size, n, f);
    off_t at = ftello(f);
    size_t got = fread(buf, size, n, f);
    if (got) note_read(fd, at);
    return got;
}

static ssize_t my_read(int fd, void *buf, size_t len) {
    if (fd < 0 || fd >= MAX_FDS || !g_fd_path[fd]) return read(fd, buf, len);
    off_t at = lseek(fd, 0, SEEK_CUR);
    ssize_t got = read(fd, buf, len);
    if (got > 0) note_read(fd, at);
    return got;
}

static ssize_t my_pread(int fd, void *buf, size_t len, off_t off) {
    ssize_t got = pread(fd, buf, len, off);
    if (got > 0) note_read(fd, off);
    return got;
}

#define INTERPOSE(replacement, original)                                                      \
    __attribute__((used)) static const struct { const void *r; const void *o; }               \
        interpose_##original __attribute__((section("__DATA,__interpose"))) = {              \
            (const void *)(unsigned long)&replacement, (const void *)(unsigned long)&original}

INTERPOSE(my_open, open);
INTERPOSE(my_openat, openat);
INTERPOSE(my_fopen, fopen);
INTERPOSE(my_close, close);
INTERPOSE(my_fclose, fclose);
INTERPOSE(my_fread, fread);
INTERPOSE(my_read, read);
INTERPOSE(my_pread, pread);

// ================================================================ worker: load songs

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;

static char g_last_key[256], g_last_archive[1024];
static double g_last_load;
static char g_lp_selected[128];      // Learn & Play: the arrangement the game opened last (g_state_lock)
static unsigned g_lp_selected_gen;   // the g_song_gen of its song
static void log_and_keep_song(song *s, const char *key, const char *path, double t, const char *selected);

static int g_open_hook;       // RS Re-ARMed's FrontEnd_OpenFile hook is set
static int g_sng_opens_seen;  // the open hook reports songs (RS Re-ARMed): file reads don't, so no song loads twice

static void handle_read(const read_event *ev) {
    if (g_sng_opens_seen) return;
    rs_psarc *p = archive(ev->path);
    if (!p) return;
    const rs_entry *e = rs_psarc_entry_at(p, (uint64_t)ev->off);
    if (!e || strncmp(e->path, "songs/bin/macos/", 16) || !ends_with(e->path, ".sng")) return;
    const char *base = e->path + 16, *us = strrchr(base, '_');
    if (!us) return;
    char key[256];
    snprintf(key, sizeof key, "%.*s", (int)(us - base), base);
    // The game reads all arrangements of a song together; one load = reads within 10 s.
    double t = now_s();
    if (!strcmp(key, g_last_key) && !strcmp(ev->path, g_last_archive) && t - g_last_load < 10) {
        g_last_load = t;
        return;
    }
    snprintf(g_last_key, sizeof g_last_key, "%s", key);
    snprintf(g_last_archive, sizeof g_last_archive, "%s", ev->path);
    g_last_load = t;

    song *s = load_song(p, key);
    if (!s) return;
    log_and_keep_song(s, key, ev->path, t, NULL);
}

// The song just loaded: logged, then g_song. selected: the arrangement the game opened (Learn & Play).
static void log_and_keep_song(song *s, const char *key, const char *path, double t, const char *selected) {
    for (int i = 0; i < s->narr; i++) snprintf(s->arr[i].archive, sizeof s->arr[i].archive, "%s", path);
    logline("song %s loaded by the game from %s: %d arrangements read in %.0f ms", key, short_path(path),
            s->narr, (now_s() - t) * 1000);
    for (int i = 0; i < s->narr; i++) {
        const arrangement *a = &s->arr[i];
        char changes[1024] = "", extra[1024] = "";
        size_t at = 0;
        for (int c = 0; c < a->nch && at < sizeof changes - 32; c++) {
            int slot = slot_of_change(a, a->ch[c].id);
            at += (size_t)snprintf(changes + at, sizeof changes - at, "%s%.3f->%s", c ? " " : "", a->ch[c].time,
                                   slot >= 0 ? SLOT_NAMES[slot] : "?");
        }
        for (int k = STOCK_SLOTS; k < NSLOTS; k++)  // an RS Extended Range chart's Tone_E..Tone_Z
            if (a->slots[k][0]) {
                strlcat(extra, " ", sizeof extra);
                strlcat(extra, SLOT_NAMES[k], sizeof extra);
                strlcat(extra, "=", sizeof extra);
                strlcat(extra, a->slots[k], sizeof extra);
            }
        logline("  %s: Base=%s A=%s B=%s C=%s D=%s%s; changes: %s", a->name, a->slots[0], a->slots[1], a->slots[2],
                a->slots[3], a->slots[4], extra, a->nch ? changes : "none");
    }
    pthread_mutex_lock(&g_state_lock);
    song *old = g_song;
    g_song = s;
    g_song_gen++;
    g_song_loaded_at = t;
    if (selected) snprintf(g_lp_selected, sizeof g_lp_selected, "%s", selected), g_lp_selected_gen = g_song_gen;
    pthread_mutex_unlock(&g_state_lock);
    free(old);
}

// ---------------------------------------------------------------- RS Re-ARMed: the opened .sng
// Both editions' game opens a song's .sng through its own FrontEnd_OpenFile, which RS Re-ARMed lets a mod
// hook by name. Learn & Play opens the one arrangement that's played; the Mac edition opens them all as the
// song loads, so there the arrangement still comes from the memory scan.

// The archive (dlc/, its folders, then the game folder) whose table of contents has `entry`.
static int lp_find_archive(const char *dir, const char *entry, int depth, char *out, size_t outlen) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[1400];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (e->d_type == DT_DIR) {
            if (depth > 0) found = lp_find_archive(path, entry, depth - 1, out, outlen);
            continue;
        }
        if (!is_archive(path)) continue;
        rs_psarc *p = rs_psarc_open(path);
        if (p && rs_psarc_find(p, entry)) snprintf(out, outlen, "%s", path), found = 1;
        rs_psarc_close(p);
    }
    closedir(d);
    return found;
}

// The archive among those the game has open whose table of contents has `entry`: the game opens a song's
// archive to load it, and a library can be thousands of archives.
static int open_archive_with(const char *entry, char *out, size_t outlen) {
    int max = getdtablesize();
    char path[MAXPATHLEN];
    for (int fd = 0; fd < max && fd < 16384; fd++) {
        if (fcntl(fd, F_GETPATH, path) < 0 || !is_archive(path)) continue;
        rs_psarc *p = rs_psarc_open(path);
        int has = p && rs_psarc_find(p, entry);
        rs_psarc_close(p);
        if (!has) continue;
        snprintf(out, outlen, "%s", path);
        return 1;
    }
    return 0;
}

static void handle_opened_sng(const char *name) {
    static char last[128];
    static double last_at;
    size_t n = strlen(name);
    const char *us = strrchr(name, '_');
    if (!us || us == name || ends_with(name, "_vocals") || ends_with(name, "_jvocals")) return;
    char key[128], entry[300], path[1400] = "", dlc[1100];
    snprintf(key, sizeof key, "%.*s", (int)(us - name), name);
    double t = now_s();
    // One load: Learn & Play opens an arrangement once (again within 3 s is the same load); the Mac edition
    // opens all of a song's together, as it reads them (handle_read).
    const char *what = g_lp ? name : key;
    int again = !strcmp(what, last) && t - last_at < (g_lp ? 3 : 10);
    if (again && !g_lp) last_at = t;
    if (again) return;
    snprintf(last, sizeof last, "%s", what);
    last_at = t;
    g_sng_opens_seen = 1;
    snprintf(dlc, sizeof dlc, "%s/dlc", g_lp_game_dir);
    // A Mac archive has the song in songs/bin/macos/, a Windows one in songs/bin/generic/: Learn & Play's, and
    // one a mod serves to the Mac edition as a Mac archive
    int found = 0;
    for (int generic = g_lp; generic < 2 && !found; generic++) {
        snprintf(entry, sizeof entry, "songs/bin/%s/%.*s.sng", generic ? "generic" : "macos", (int)n, name);
        found = open_archive_with(entry, path, sizeof path) || lp_find_archive(dlc, entry, 3, path, sizeof path) ||
                lp_find_archive(g_lp_game_dir, entry, 0, path, sizeof path);
    }
    if (!found) {
        logline("the game opened %s.sng, which no archive in %s has", name, g_lp_game_dir);
        return;
    }
    rs_psarc *p = archive(path);
    song *s = p ? load_song(p, key) : NULL;
    if (s) log_and_keep_song(s, key, path, t, g_lp ? name : NULL);
}

static void lp_enqueue(const char *name) {
    char *copy = strdup(name);
    if (!copy) return;
    pthread_mutex_lock(&g_q_lock);
    if (g_qtail - g_qhead < QUEUE) {
        g_q[g_qtail++ % QUEUE] = (read_event){copy, -1};
        pthread_cond_signal(&g_q_cond);
        copy = NULL;
    } else {
        g_dropped++;
    }
    pthread_mutex_unlock(&g_q_lock);
    free(copy);
}

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_q_lock);
        while (g_qhead == g_qtail) pthread_cond_wait(&g_q_cond, &g_q_lock);
        read_event ev = g_q[g_qhead++ % QUEUE];
        unsigned dropped = g_dropped;
        g_dropped = 0;
        pthread_mutex_unlock(&g_q_lock);
        if (dropped) logline("warning: %u read events dropped (queue full)", dropped);
        if (ev.off == -1) handle_opened_sng(ev.path);
        else handle_read(&ev);
        free(ev.path);
    }
    return NULL;
}

// ================================================================ memory scanning

static uint64_t g_own_lo, g_own_hi;  // our own image

static void *own_alloc(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, VM_MAKE_TAG(OUR_TAG), 0);
    return p == MAP_FAILED ? NULL : p;
}

static uint64_t g_bytes_read;  // by safe_read, which is how the tracker tells if scans ran during a stall

// At most two kernel pages per call: the kernel copies that much, but a larger read is a virtual
// copy, which write-protects those pages of the game until it next writes them. Each write is
// then a copy-on-write fault, and the call holds the game's VM map while it marks them.
static int safe_read(uint64_t addr, void *buf, size_t len) {
    const size_t most = 2 * vm_kernel_page_size;
    for (size_t off = 0; off < len; off += most) {
        mach_vm_size_t n = len - off < most ? len - off : most, got = 0;
        if (mach_vm_read_overwrite(mach_task_self(), addr + off, n, (mach_vm_address_t)buf + off, &got) != KERN_SUCCESS ||
            got != n)
            return 0;
    }
    __atomic_add_fetch(&g_bytes_read, len, __ATOMIC_RELAXED);
    return 1;
}

// Memory region tags (VM_MEMORY_*: malloc zones, stacks, graphics, ...). Each search learns which
// tags hold what it looks for and then scans only those, falling back to a full scan now and
// then. What was learned is saved, so the next game session starts with narrow scans.
typedef struct { uint64_t w[4]; } tagset;

static int tags_has(const tagset *t, int tag) { return tag >= 0 && tag < 256 && (t->w[tag >> 6] >> (tag & 63) & 1); }
static int tags_empty(const tagset *t) { return !(t->w[0] | t->w[1] | t->w[2] | t->w[3]); }

static int tags_add(tagset *t, int tag) {
    if (tag < 0 || tag >= 256 || tags_has(t, tag)) return 0;
    t->w[tag >> 6] |= 1ULL << (tag & 63);
    return 1;
}

static void tags_str(const tagset *t, char *out, size_t outlen) {
    out[0] = 0;
    for (int i = 0; i < 256; i++)
        if (tags_has(t, i)) {
            char n[8];
            snprintf(n, sizeof n, " %d", i);
            strlcat(out, n, outlen);
        }
}

// Tag of the region containing addr, or -1.
static int tag_of(uint64_t addr) {
    mach_vm_address_t a = addr;
    mach_vm_size_t s = 0;
    vm_region_extended_info_data_t info;
    mach_msg_type_number_t cnt = VM_REGION_EXTENDED_INFO_COUNT;
    mach_port_t obj;
    if (mach_vm_region(mach_task_self(), &a, &s, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &cnt, &obj) !=
        KERN_SUCCESS)
        return -1;
    return a <= addr && addr < a + s ? (int)info.user_tag : -1;
}

enum { TAGS_ARRANGEMENT, TAGS_BANNER, TAGS_TIMER, TAGS_PLAY, TAGS_STATS, NTAGS };
static const char *TAG_NAMES[NTAGS] = {"arrangement", "banner", "timer", "play", "stats"};
static tagset g_tags[NTAGS];
static pthread_mutex_t g_tags_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_tags_file[1024];

static void tags_save(void) {
    FILE *f = fopen(g_tags_file, "w");
    if (!f) return;
    for (int k = 0; k < NTAGS; k++) {
        char s[1024];
        tags_str(&g_tags[k], s, sizeof s);
        fprintf(f, "%s%s\n", TAG_NAMES[k], s);
    }
    fclose(f);
}

static void tags_load(void) {
    FILE *f = fopen(g_tags_file, "r");
    if (!f) return;
    char line[1100];
    while (fgets(line, sizeof line, f)) {
        char *rest = strchr(line, ' ');
        if (!rest) continue;
        *rest++ = 0;
        for (int k = 0; k < NTAGS; k++)
            if (!strcmp(line, TAG_NAMES[k]))
                for (char *tok = strtok(rest, " \n"); tok; tok = strtok(NULL, " \n")) tags_add(&g_tags[k], atoi(tok));
    }
    fclose(f);
}

// Remember that `what` was found at addr; saves when this is a new tag for it.
static void tags_learn(int what, uint64_t addr) {
    int tag = tag_of(addr);
    pthread_mutex_lock(&g_tags_lock);
    int added = tags_add(&g_tags[what], tag);
    if (added) tags_save();
    pthread_mutex_unlock(&g_tags_lock);
    if (added) logline("learned: %s data lives in memory tagged %d", TAG_NAMES[what], tag);
}

// The tags to scan for `what`, or NULL (= everything) if nothing is known yet.
static const tagset *tags_for(int what, tagset *copy) {
    pthread_mutex_lock(&g_tags_lock);
    *copy = g_tags[what];
    pthread_mutex_unlock(&g_tags_lock);
    return tags_empty(copy) ? NULL : copy;
}

// Calls fn(base, data, len, ctx) for every chunk of the game's writable data (only regions with
// a tag in `only`, if given); fn returns 0 to stop. buf must be a CHUNK-sized own_alloc buffer.
// Returns the bytes scanned.
typedef int (*chunk_fn)(uint64_t base, const uint8_t *data, size_t len, void *ctx);

// scan() between lo and hi only.
static uint64_t scan_between(uint8_t *buf, const tagset *only, uint64_t lo, uint64_t hi, chunk_fn fn, void *ctx) {
    uint64_t total = 0;
    mach_vm_address_t a = lo;
    while (a < hi) {
        mach_vm_size_t s = 0;
        vm_region_extended_info_data_t info;
        mach_msg_type_number_t cnt = VM_REGION_EXTENDED_INFO_COUNT;
        mach_port_t obj;
        if (mach_vm_region(mach_task_self(), &a, &s, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &cnt, &obj) !=
            KERN_SUCCESS)
            break;
        int rw = (info.protection & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE) &&
                 !(info.protection & VM_PROT_EXECUTE);
        int ours = info.user_tag == OUR_TAG || info.user_tag == VM_MEMORY_STACK ||
                   (a < g_own_hi && a + s > g_own_lo);
        int empty = info.pages_resident == 0 && info.pages_swapped_out == 0;
        int wanted = !only || tags_has(only, (int)info.user_tag);
        if (a >= hi) break;               // the next region starts past hi
        if (a < lo) s -= lo - a, a = lo;  // the region lo is in
        if (s > hi - a) s = hi - a;
        if (rw && !ours && !empty && wanted) {
            for (mach_vm_size_t off = 0; off < s; off += CHUNK) {
                size_t len = s - off < CHUNK ? (size_t)(s - off) : CHUNK;
                if (!safe_read(a + off, buf, len)) continue;
                total += len;
                if (!fn(a + off, buf, len, ctx)) return total;
            }
        }
        a += s;
    }
    return total;
}

static uint64_t scan(uint8_t *buf, const tagset *only, chunk_fn fn, void *ctx) {
    return scan_between(buf, only, g_scan_lo, g_scan_hi, fn, ctx);
}

// Address ranges for narrow scans: windows of RANGE_HALF on both sides of where something was
// found, within its VM region, most recent first. A tag (scan's `only`) can cover most of the
// heap (in RS Re-ARMed, MALLOC_SMALL is ~800 MB); these cover a few MB. Small strings made by
// the same code still land in different malloc regions (one per CPU), so they add up: room for
// one per core of a large Mac.
#define NRANGES 32
#define RANGE_HALF (8ULL << 20)
typedef struct { uint64_t lo[NRANGES], hi[NRANGES]; int n; } rangeset;

static void ranges_learn(rangeset *r, uint64_t a) {
    mach_vm_address_t start = a;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj;
    if (mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) !=
            KERN_SUCCESS ||
        start > a)
        return;
    uint64_t lo = a - start > RANGE_HALF ? a - RANGE_HALF : start;
    uint64_t hi = start + size - a > RANGE_HALF ? a + RANGE_HALF : start + size;
    // Merge with every range it overlaps, then put it first (dropping the oldest if full).
    int k = 0;
    for (int i = 0; i < r->n; i++) {
        if (r->lo[i] < hi && lo < r->hi[i]) {
            if (r->lo[i] < lo) lo = r->lo[i];
            if (r->hi[i] > hi) hi = r->hi[i];
        } else if (k < NRANGES - 1) {
            r->lo[k] = r->lo[i], r->hi[k] = r->hi[i], k++;
        }
    }
    memmove(r->lo + 1, r->lo, k * sizeof r->lo[0]);
    memmove(r->hi + 1, r->hi, k * sizeof r->hi[0]);
    r->lo[0] = lo, r->hi[0] = hi, r->n = k + 1;
}

// scan() over the ranges only.
typedef struct { chunk_fn fn; void *ctx; int stopped; } scan_stop;

static int until_stopped(uint64_t base, const uint8_t *d, size_t len, void *ctx) {
    scan_stop *st = ctx;
    return !(st->stopped = !st->fn(base, d, len, st->ctx));
}

static uint64_t scan_ranges(uint8_t *buf, const rangeset *r, chunk_fn fn, void *ctx) {
    uint64_t total = 0;
    scan_stop st = {fn, ctx, 0};
    for (int i = 0; i < r->n && !st.stopped; i++) total += scan_between(buf, NULL, r->lo[i], r->hi[i], until_stopped, &st);
    return total;
}

// ================================================================ scan threads' CPU time

// Logged every 30 s while a song is selected, to see what the scans cost the game.
enum { CPU_SEARCHER, CPU_BANNERS, CPU_STATS, NCPU };
static const char *const CPU_NAMES[NCPU] = {"timer/arrangement search", "banner watch", "note statistics"};
static mach_port_t g_cpu_thread[NCPU];

static void cpu_register(int which) { g_cpu_thread[which] = mach_thread_self(); }

static double cpu_seconds(int which) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
    if (!g_cpu_thread[which] ||
        thread_info(g_cpu_thread[which], THREAD_BASIC_INFO, (thread_info_t)&info, &cnt) != KERN_SUCCESS)
        return 0;
    return info.user_time.seconds + info.user_time.microseconds / 1e6 + info.system_time.seconds +
           info.system_time.microseconds / 1e6;
}

static void cpu_log(void) {
    static double last[NCPU], last_at;
    static integer_t last_cow;
    double t = now_s();
    if (t - last_at < 30) return;
    task_events_info_data_t ev = {0};
    mach_msg_type_number_t evn = TASK_EVENTS_INFO_COUNT;
    task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&ev, &evn);
    char line[256] = "";
    for (int i = 0; i < NCPU; i++) {
        double c = cpu_seconds(i);
        if (last_at > 0) {
            char part[64];
            snprintf(part, sizeof part, "%s%s %.0f ms", i ? ", " : "", CPU_NAMES[i], (c - last[i]) * 1000);
            strlcat(line, part, sizeof line);
        }
        last[i] = c;
    }
    if (last_at > 0) logline("CPU over the last %.0f s: %s; copy-on-write faults %d", t - last_at, line, ev.cow_faults - last_cow);
    last_cow = ev.cow_faults;
    last_at = t;
}

// A 32-byte small-buffer string {char buf[16] | char *ptr; char *end; char *cap}.
static void read_sso(uint64_t addr, char *out, size_t outlen) {
    uint64_t f[4];
    out[0] = 0;
    if (!safe_read(addr, f, sizeof f)) return;
    uint64_t end = f[2], p = (addr <= end && end <= addr + 16) ? addr : f[0];
    if (end < p || end - p >= outlen || end - p >= 256) return;
    if (end > p && !safe_read(p, out, (size_t)(end - p))) return;
    out[end - p] = 0;
}

// ================================================================ arrangement detection

typedef struct { uint64_t want; uint64_t hits[512]; int n; } ptr_search;

static int find_ptr(uint64_t base, const uint8_t *d, size_t len, void *ctx) {
    ptr_search *ps = ctx;
    for (size_t i = 0; i + 8 <= len; i += 8) {
        uint64_t v;
        memcpy(&v, d + i, 8);
        if (v == ps->want) {
            ps->hits[ps->n++] = base + i;
            if (ps->n == 512) return 0;
        }
    }
    return 1;
}

// Unslid image address + g_slide = address in this process. Under Rosetta it's dyld's slide of the
// executable; RS Re-ARMed exports its own (rc_slide), set when the game starts, after our
// constructor: the threads that use it wait for it (wait_for_image).
static uint64_t g_slide;
static const uint64_t *g_rc_slide;

static void wait_for_image(void) {
    if (!g_rc_slide) return;
    uint64_t s;
    while (!(s = __atomic_load_n(g_rc_slide, __ATOMIC_ACQUIRE))) usleep(100000);
    if (g_lp) g_scan_lo = s, g_scan_hi = s + (1ULL << 32);
    if (!__atomic_exchange_n(&g_slide, s, __ATOMIC_RELAXED))
        logline(g_lp ? "RS Re-ARMed Learn & Play: guest memory at 0x%llx" : "RS Re-ARMed: game image slide 0x%llx",
                (unsigned long long)s);
}

// dyld applies __interpose only for libraries loaded at launch; RS Re-ARMed loads this library from
// its mods folder, by dlopen. There the game's code is the original x86_64 image's, recompiled, and
// it calls a libc function through the image's own import slot, which RS Re-ARMed fills (with dlsym)
// when the game starts, just after it sets rc_slide, and reads at every call. So once that's done,
// the slots that hold the libc functions we interpose are pointed at our replacements.
// Writes a pointer; a read-only page is made writable for it and then gets its protection back.
static int write_pointer(void **at, void *value) {
    mach_vm_address_t page = (mach_vm_address_t)at & ~(mach_vm_address_t)(vm_page_size - 1), addr = page;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count,
                       &object) != KERN_SUCCESS || addr > page)
        return 0;
    if (info.protection & VM_PROT_WRITE) {
        *at = value;
        return 1;
    }
    if (mach_vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ | VM_PROT_WRITE) != KERN_SUCCESS) return 0;
    *at = value;
    mach_vm_protect(mach_task_self(), page, vm_page_size, 0, info.protection);
    return 1;
}

static void *patch_game_imports(void *arg) {
    (void)arg;
    const struct { void *libc, *ours; } fns[] = {
        {(void *)open, (void *)my_open},     {(void *)openat, (void *)my_openat}, {(void *)fopen, (void *)my_fopen},
        {(void *)close, (void *)my_close},   {(void *)fclose, (void *)my_fclose}, {(void *)fread, (void *)my_fread},
        {(void *)read, (void *)my_read},     {(void *)pread, (void *)my_pread},
    };
    if (!g_rc_slide || g_lp) return NULL;  // the Steam game: __interpose did it; Learn & Play: the open hook
    wait_for_image();
    const struct mach_header_64 *h = (const void *)(uintptr_t)(IMAGE_BASE + g_slide);
    // The binds take milliseconds after rc_slide; try for a few seconds until the slots are there.
    for (int tries = 0; tries < 50; tries++) {
        usleep(100000);
        if (h->magic != MH_MAGIC_64) continue;
        int done = 0, slots = 0;
        const struct load_command *lc = (const void *)(h + 1);
        for (uint32_t i = 0; i < h->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize)) {
            if (lc->cmd != LC_SEGMENT_64) continue;
            const struct segment_command_64 *sg = (const void *)lc;
            const struct section_64 *sec = (const void *)(sg + 1);
            for (uint32_t s = 0; s < sg->nsects; s++, sec++) {
                uint32_t type = sec->flags & SECTION_TYPE;
                if (type != S_NON_LAZY_SYMBOL_POINTERS && type != S_LAZY_SYMBOL_POINTERS) continue;
                void **ptrs = (void **)(uintptr_t)(sec->addr + g_slide);
                for (uint64_t k = 0; k < sec->size / sizeof(void *); k++) {
                    slots += ptrs[k] != NULL;
                    for (size_t f = 0; f < sizeof fns / sizeof fns[0]; f++) {
                        if (ptrs[k] != fns[f].libc) continue;
                        done += write_pointer(&ptrs[k], fns[f].ours);
                        break;
                    }
                }
            }
        }
        if (done) {
            logline("RS Re-ARMed: file calls: %d of the game's import slots (%d bound)", done, slots);
            return NULL;
        }
    }
    if (!g_open_hook) logline("RS Re-ARMed: the game's file imports were not found: songs won't be seen");
    return NULL;
}

// Name of the selected arrangement of song `key` (its object exists twice), or "". Scans only
// the learned memory tags when `narrow` and some are known.
static void selected_arrangement(uint8_t *buf, const char *key, int narrow, char *out, size_t outlen) {
    static ptr_search ps;  // in our image: never scanned
    ps.want = ARRANGEMENT_VTABLE + g_slide;
    ps.n = 0;
    double t0 = now_s();
    tagset tags;
    const tagset *only = narrow ? tags_for(TAGS_ARRANGEMENT, &tags) : NULL;
    uint64_t bytes = scan(buf, only, find_ptr, &ps);
    char names[512][64];
    int count[512] = {0}, distinct = 0;
    out[0] = 0;
    size_t kl = strlen(key);
    for (int i = 0; i < ps.n; i++) {
        char name[64];
        read_sso(ps.hits[i] + ARR_NAME, name, sizeof name);
        if (!name[0]) continue;
        int j = 0;
        while (j < distinct && strcmp(names[j], name)) j++;
        if (j == distinct) snprintf(names[distinct++], sizeof names[0], "%s", name);
        count[j]++;
    }
    for (int j = 0; j < distinct; j++)
        if (count[j] > 1 && !strncasecmp(names[j], key, kl) && names[j][kl] == '_')
            snprintf(out, outlen, "%s", names[j]);
    if (out[0])
        for (int i = 0; i < ps.n; i++) {
            char name[64];
            read_sso(ps.hits[i] + ARR_NAME, name, sizeof name);
            if (!strcmp(name, out)) tags_learn(TAGS_ARRANGEMENT, ps.hits[i]);
        }
    logline("arrangement scan (%s): %d objects, %d names, %.0f MB in %.0f ms -> %s", only ? "narrow" : "full", ps.n,
            distinct, bytes / 1048576.0, (now_s() - t0) * 1000, out[0] ? out : "(none for this song yet)");
}

// ================================================================ tones of an arrangement

// Lower-cased words of s, sorted, joined by one space.
static void word_set(const char *s, char *out, size_t outlen) {
    char words[16][48];
    int n = 0;
    while (*s && n < 16) {
        while (*s == ' ') s++;
        int k = 0;
        while (*s && *s != ' ') {
            if (k < 47) words[n][k++] = (char)tolower((unsigned char)*s);
            s++;
        }
        words[n][k] = 0;
        if (k) n++;
    }
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && strcmp(words[j - 1], words[j]) > 0; j--) {
            char t[48];
            memcpy(t, words[j], 48);
            memcpy(words[j], words[j - 1], 48);
            memcpy(words[j - 1], t, 48);
        }
    out[0] = 0;
    for (int i = 0; i < n; i++) {
        strlcat(out, i ? " " : "", outlen);
        strlcat(out, words[i], outlen);
    }
}

// The banner shows a tone's tags joined, e.g. CLEAN + CHORUS -> "Clean Chorus".
static int banner_matches(const char *text, const arrangement *a, int slot) {
    const rs_tone_def *d = tone_def(a, slot);
    char tw[256], dw[256] = "", all[256] = "";
    word_set(text, tw, sizeof tw);
    if (d) {
        for (int i = 0; i < d->ndesc; i++) {
            if (!strcasecmp(d->desc[i], text)) return 1;
            strlcat(all, " ", sizeof all);
            strlcat(all, d->desc[i], sizeof all);
        }
        word_set(all, dw, sizeof dw);
        if (tw[0] && !strcmp(tw, dw)) return 1;
    }
    return text[0] && strcasestr(tone_key(a, slot), text) != NULL;
}

static int banner_slot(const arrangement *a, const char *text) {
    for (int slot = 0; slot < NSLOTS; slot++)
        if (a->slots[slot][0] && banner_matches(text, a, slot)) return slot;
    return -1;
}

// ================================================================ shared tracking state

static arrangement g_arr;           // selected arrangement (a copy, owned here)
static char g_parts[8192];          // JSON "parts" of the song of g_arr (see build_parts)
static int g_have_arr;
static unsigned g_arr_gen;          // +1 per arrangement selection

#define POOL 64
static uint64_t g_pool[POOL];       // song timer candidates (addresses of doubles)
static int g_npool;
static uint64_t g_timer;            // the confirmed song timer, or 0
static int g_confirmed;

// Hold: no timed tone changes until the song's live play record (or a banner) shows that this
// song is the one playing. Set when the song timer goes back (a restart, a jump back, or another
// song started, whose files the game may not have read now) and when an arrangement is picked
// while a timer from an earlier song is confirmed (it still shows where that song stopped).
// g_hold_from is the timer's value after it went back (-1: not gone back yet); the searcher
// drops the song when the timer runs on from there without the play record (see searcher).
static int g_hold;
static double g_hold_from;
static int g_hold_misses;

typedef struct { double seen; char text[96]; } banner;
#define PENDING 16
static banner g_banners[PENDING];   // banners seen but not yet handled
static int g_nbanners;

static int read_timer(uint64_t addr, double *v) {
    return safe_read(addr, v, 8) && *v == *v && *v >= 0 && *v < 100000;
}

// ================================================================ searcher: arrangement + timer

// Text search: every address of pat (plen bytes) in a chunk, up to 300.
typedef struct { char pat[300]; size_t plen; uint64_t hits[300]; int n; } banner_search;

static int find_text(uint64_t base, const uint8_t *d, size_t len, void *ctx) {
    banner_search *bs = ctx;
    const uint8_t *p = d, *end = d + len;
    while (p < end && (p = memmem(p, (size_t)(end - p), bs->pat, bs->plen))) {
        bs->hits[bs->n++] = base + (uint64_t)(p - d);
        if (bs->n == 300) return 0;
        p++;
    }
    return 1;
}

// Song timer search (doubles in seconds). Each candidate keeps its value and the moment it was
// read, so a pass compares each value against its own elapsed time.
typedef struct { uint64_t *a; float *v; float *t; size_t n, cap; } tset;
static tset g_ts;

static void ts_free(void) {
    if (g_ts.a) munmap(g_ts.a, g_ts.cap * 8);
    if (g_ts.v) munmap(g_ts.v, g_ts.cap * 4);
    if (g_ts.t) munmap(g_ts.t, g_ts.cap * 4);
    memset(&g_ts, 0, sizeof g_ts);
}

static void *grow(void *old, size_t old_bytes, size_t new_bytes) {
    void *p = own_alloc(new_bytes);
    if (p && old) {
        memcpy(p, old, old_bytes);
        munmap(old, old_bytes);
    }
    return p;
}

static void ts_add(uint64_t a, double v, float when) {
    if (g_ts.n == g_ts.cap) {
        size_t cap = g_ts.cap ? g_ts.cap * 2 : 1 << 18;
        uint64_t *na = grow(g_ts.a, g_ts.cap * 8, cap * 8);
        float *nv = grow(g_ts.v, g_ts.cap * 4, cap * 4), *nt = grow(g_ts.t, g_ts.cap * 4, cap * 4);
        if (!na || !nv || !nt) return;  // out of memory: keep what we have
        g_ts.a = na, g_ts.v = nv, g_ts.t = nt, g_ts.cap = cap;
    }
    g_ts.a[g_ts.n] = a, g_ts.v[g_ts.n] = (float)v, g_ts.t[g_ts.n++] = when;
}

static int snap_doubles(uint64_t base, const uint8_t *d, size_t len, void *ctx) {
    (void)ctx;
    float when = (float)now_s();
    for (size_t i = 0; i + 8 <= len; i += 8) {
        double v;
        memcpy(&v, d + i, 8);
        if (v >= 0.5 && v <= 1000) ts_add(base + i, v, when);
    }
    return 1;
}

// Keep candidates that advanced at 0.97..1.03 s per second since they were last read.
static void rate_pass(uint8_t *win) {
    uint64_t wbase = 0, wlen = 0;
    float when = 0;
    size_t k = 0;
    for (size_t i = 0; i < g_ts.n; i++) {
        uint64_t a = g_ts.a[i];
        if (a < wbase || a + 8 > wbase + wlen) {
            wbase = a & ~(uint64_t)0xfff;
            wlen = CHUNK;
            while (wlen >= 0x1000 && !safe_read(wbase, win, wlen)) wlen /= 2;  // shorter near a region end
            if (wlen < 0x1000) wlen = 0;
            when = (float)now_s();
            if (a + 8 > wbase + wlen) continue;
        }
        double v;
        memcpy(&v, win + (a - wbase), 8);
        float dt = when - g_ts.t[i];
        if (dt < 0.2f) {
            g_ts.a[k] = a, g_ts.v[k] = g_ts.v[i], g_ts.t[k++] = g_ts.t[i];
            continue;
        }
        double rate = (v - g_ts.v[i]) / dt;
        if (rate >= 0.97 && rate <= 1.03) g_ts.a[k] = a, g_ts.v[k] = (float)v, g_ts.t[k++] = when;
    }
    g_ts.n = k;
}

static int stale(unsigned gen) {
    pthread_mutex_lock(&g_state_lock);
    int s = g_arr_gen != gen || g_confirmed;
    pthread_mutex_unlock(&g_state_lock);
    return s;
}

static void timer_search(uint8_t *buf, unsigned gen) {
    // Four rounds out of five only in the learned tags (if any), every fifth round everywhere.
    static unsigned round;
    tagset tags;
    const tagset *only = round++ % 5 != 4 ? tags_for(TAGS_TIMER, &tags) : NULL;
    double t0 = now_s();
    uint64_t bytes = scan(buf, only, snap_doubles, NULL);
    size_t snapped = g_ts.n;
    for (int pass = 1; pass <= 3 && g_ts.n; pass++) {
        for (int i = 0; i < 10 && !stale(gen); i++) usleep(100000);
        if (stale(gen)) break;
        rate_pass(buf);
    }
    int added = 0;
    pthread_mutex_lock(&g_state_lock);
    if (g_arr_gen == gen && !g_confirmed) {
        for (size_t i = 0; i < g_ts.n && i < 50; i++) {
            int dup = 0;
            for (int j = 0; j < g_npool; j++) dup |= g_pool[j] == g_ts.a[i];
            if (dup) continue;
            if (g_npool == POOL) memmove(g_pool, g_pool + 1, (POOL - 1) * 8), g_npool--;
            g_pool[g_npool++] = g_ts.a[i];
            added++;
        }
    }
    int pool = g_npool;
    pthread_mutex_unlock(&g_state_lock);
    logline("timer search (%s, %.0f MB): %zu doubles, %zu ticking, +%d candidates (pool %d) in %.1f s",
            only ? "narrow" : "full", bytes / 1048576.0, snapped, g_ts.n, added, pool, now_s() - t0);
    ts_free();
    if (!snapped) usleep(1000000);  // nothing to watch: the passes' waits didn't run
}

// ================================================================ play record

// While a song plays, the game keeps a record of its audio play event: the event name
// "Play_<SongKey>" as a 32-byte string (inline or on the heap), then the song position as float
// seconds (+PLAY_POS) and int32 milliseconds (+PLAY_MS). Copies from earlier plays linger with
// their position frozen, so only a record whose milliseconds advance counts. The song timer
// equals its position; this confirms the timer in songs without tone changes and checks it in
// every song (a confirmed timer can be freed, and a clock started with the song can pass the
// banner check).
#define PLAY_RECS 32
typedef struct { uint64_t want[PLAY_RECS], lo, hi; int nwant; uint64_t hits[PLAY_RECS]; int n; } ptrs_search;

static int find_ptrs(uint64_t base, const uint8_t *d, size_t len, void *ctx) {
    ptrs_search *ps = ctx;
    for (size_t i = 0; i + 8 <= len; i += 8) {
        uint64_t v;
        memcpy(&v, d + i, 8);
        if (v < ps->lo || v > ps->hi) continue;
        for (int j = 0; j < ps->nwant; j++)
            if (v == ps->want[j]) {
                ps->hits[ps->n++] = base + i;
                if (ps->n == PLAY_RECS) return 0;
                break;
            }
    }
    return 1;
}

// Position (ms) in the record at a whose name is the len-byte text at text, or -1.
static int32_t play_ms(uint64_t a, uint64_t text, size_t len) {
    uint8_t r[PLAY_MS + 4];
    if (!safe_read(a, r, sizeof r)) return -1;
    uint64_t first, end;
    float pos;
    int32_t ms;
    memcpy(&first, r, 8);
    memcpy(&end, r + 0x10, 8);
    memcpy(&pos, r + PLAY_POS, 4);
    memcpy(&ms, r + PLAY_MS, 4);
    if (end != text + len || (text != a && first != text)) return -1;
    double diff = pos * 1000.0 - ms;
    return ms >= 0 && ms < 100000000 && diff > -2 && diff < 2 ? ms : -1;
}

// Learn & Play: the record's layout there is not known, and its strings are not the Mac's. Near
// each copy of the name, and near each 4-byte pointer to one, a float that advances with the song
// (seconds) is the position: read twice, 300 ms apart. A wrong one matches no timer candidate.
typedef struct { uint32_t want[PLAY_RECS]; int nwant; uint64_t hits[PLAY_RECS]; int n; } ptrs32_search;

static int find_ptrs32(uint64_t base, const uint8_t *d, size_t len, void *ctx) {
    ptrs32_search *ps = ctx;
    for (size_t i = 0; i + 4 <= len; i += 4) {
        uint32_t v;
        memcpy(&v, d + i, 4);
        for (int j = 0; j < ps->nwant; j++)
            if (v == ps->want[j]) {
                if (ps->n == PLAY_RECS) return 0;
                ps->hits[ps->n++] = base + i;
                break;
            }
    }
    return 1;
}

#define LP_NEAR_BEFORE 0x40
#define LP_NEAR_AFTER 0x80
static double play_position_lp(uint8_t *buf, const banner_search *bs, const tagset *only) {
    static ptrs32_search ps;  // in our image: never scanned
    uint64_t bases[2 * PLAY_RECS];
    int nb = 0;
    ps.nwant = ps.n = 0;
    for (int i = 0; i < bs->n && nb < PLAY_RECS; i++) {
        bases[nb++] = bs->hits[i];
        if (bs->hits[i] >= g_slide && bs->hits[i] - g_slide < (1ULL << 32))
            ps.want[ps.nwant++] = (uint32_t)(bs->hits[i] - g_slide);
    }
    if (ps.nwant) scan(buf, only, find_ptrs32, &ps);
    for (int i = 0; i < ps.n; i++) bases[nb++] = ps.hits[i];
    enum { MAXF = 512 };
    static uint64_t at[MAXF];
    static float f0[MAXF];
    static int from_base[MAXF];
    int nf = 0;
    for (int b = 0; b < nb; b++) {
        uint8_t r[LP_NEAR_BEFORE + LP_NEAR_AFTER];
        uint64_t from = bases[b] - LP_NEAR_BEFORE;
        if (!safe_read(from, r, sizeof r)) continue;
        for (size_t o = 0; o + 4 <= sizeof r && nf < MAXF; o += 4) {
            float f;
            memcpy(&f, r + o, 4);
            if (f >= 0.05f && f < 20000.0f) at[nf] = from + o, from_base[nf] = b, f0[nf++] = f;
        }
    }
    if (!nf) return -1;
    usleep(300000);
    for (int i = 0; i < nf; i++) {
        float f1;
        if (!safe_read(at[i], &f1, 4) || f1 - f0[i] < 0.2f || f1 - f0[i] > 0.4f) continue;
        tags_learn(TAGS_PLAY, at[i]);
        static uint64_t said;
        if (said != at[i]) {
            said = at[i];
            logline("play record (Learn & Play): position float at %llx, %+lld bytes from \"%s\"", (unsigned long long)at[i],
                    (long long)(at[i] - bases[from_base[i]]), bs->pat);
        }
        return f1;
    }
    return -1;
}

// The position of the live play record of song_key in seconds (read just now), or -1 (the song
// is not playing: not started yet, paused, or left).
static double play_position(uint8_t *buf, banner_search *bs, ptrs_search *ps, const char *song_key) {
    static unsigned round;
    snprintf(bs->pat, sizeof bs->pat, "Play_%s", song_key);
    size_t len = strlen(bs->pat);
    bs->plen = len + 1;  // with the terminating 0, so not "Play_<key>_Preview"
    bs->n = 0;
    tagset tags;
    const tagset *only = round++ % 5 != 4 ? tags_for(TAGS_PLAY, &tags) : NULL;
    scan(buf, only, find_text, bs);
    if (g_lp) return play_position_lp(buf, bs, only);
    uint64_t recs[PLAY_RECS], texts[PLAY_RECS];
    int n = 0;
    ps->nwant = 0;
    for (int i = 0; i < bs->n; i++) {
        if (len < 16 && n < PLAY_RECS) recs[n] = texts[n] = bs->hits[i], n++;  // inline: the record starts with it
        else if (len >= 16 && ps->nwant < PLAY_RECS) ps->want[ps->nwant++] = bs->hits[i];
    }
    if (ps->nwant) {  // on the heap: records point to the text
        ps->lo = ~0ULL, ps->hi = 0, ps->n = 0;
        for (int j = 0; j < ps->nwant; j++) {
            if (ps->want[j] < ps->lo) ps->lo = ps->want[j];
            if (ps->want[j] > ps->hi) ps->hi = ps->want[j];
        }
        scan(buf, only, find_ptrs, ps);
        for (int i = 0; i < ps->n && n < PLAY_RECS; i++)
            if (safe_read(ps->hits[i], &texts[n], 8)) recs[n++] = ps->hits[i];
    }
    int32_t ms0[PLAY_RECS];
    for (int i = 0; i < n; i++) ms0[i] = play_ms(recs[i], texts[i], len);
    usleep(300000);
    for (int i = 0; i < n; i++) {
        int32_t ms1 = ms0[i] < 0 ? -1 : play_ms(recs[i], texts[i], len);
        if (ms1 - ms0[i] < 200 || ms1 - ms0[i] > 400) continue;
        tags_learn(TAGS_PLAY, recs[i]);
        if (texts[i] != recs[i]) tags_learn(TAGS_PLAY, texts[i]);
        return ms1 / 1000.0;
    }
    return -1;
}

// Checks the song timer against the live play record: keeps a confirmed timer that agrees,
// drops one that doesn't, and confirms a pool candidate equal to the play position.
// 1 = timer confirmed and checked, 0 = no live record, -1 = no candidate matches yet.
static int play_check(uint8_t *buf, banner_search *bs, ptrs_search *ps, unsigned gen, const char *song_key) {
    double pos = play_position(buf, bs, ps, song_key);
    if (pos < 0) return 0;
    uint64_t pool[POOL];
    pthread_mutex_lock(&g_state_lock);
    int confirmed = g_confirmed, n = g_npool;
    uint64_t timer = g_timer;
    memcpy(pool, g_pool, sizeof pool);
    pthread_mutex_unlock(&g_state_lock);
    double v;
    if (confirmed) {
        if (read_timer(timer, &v) && v - pos <= 0.1 && pos - v <= 0.1) {
            logline("song timer checked: %.2f s, the game's play position %.2f s", v, pos);
            return 1;
        }
        logline("song timer at %llx is not the song's (play position %.2f s); searching again", (unsigned long long)timer,
                pos);
        pthread_mutex_lock(&g_state_lock);
        if (g_timer == timer) g_confirmed = 0, g_timer = 0;
        pthread_mutex_unlock(&g_state_lock);
    }
    uint64_t best = 0;
    double best_d = 0.1;
    for (int c = 0; c < n; c++) {
        if (!read_timer(pool[c], &v)) continue;
        double d = v > pos ? v - pos : pos - v;
        if (d <= best_d) best_d = d, best = pool[c];
    }
    if (!best) return -1;
    pthread_mutex_lock(&g_state_lock);
    int ok = g_arr_gen == gen && !g_confirmed;
    if (ok) g_timer = best, g_confirmed = 1;
    pthread_mutex_unlock(&g_state_lock);
    if (!ok) return 0;
    logline("play record: song timer is the double at %llx (play position %.2f s, off by %.3f s)",
            (unsigned long long)best, pos, best_d);
    tags_learn(TAGS_TIMER, best);
    return 1;
}

static void *searcher(void *arg) {
    (void)arg;
    wait_for_image();
    cpu_register(CPU_SEARCHER);
    uint8_t *buf = own_alloc(CHUNK);
    banner_search *bs = own_alloc(sizeof *bs);  // patterns live in our tagged memory
    ptrs_search *ps = own_alloc(sizeof *ps);
    unsigned seen_song_gen = 0, tries_gen = 0, tries = 0, checked_gen = 0, live_gen = 0;
    double last_arr_check = 0, selected_at = 0, last_play_check = 0, live_at = 0, resumed_at = 0;
    int idle = 0;
    for (;;) {
        // Scans only while the app listens: without it they would only cost the game time.
        if (!listener_present()) {
            idle = 1;
            usleep(1000000);
            continue;
        }
        if (idle) idle = 0, resumed_at = now_s();
        pthread_mutex_lock(&g_state_lock);
        unsigned song_gen = g_song_gen;
        double loaded_at = g_song_loaded_at;
        char key[128] = "";
        if (g_song) snprintf(key, sizeof key, "%s", g_song->key);
        int have = g_have_arr, confirmed = g_confirmed, changes = g_arr.nch, hold = g_hold;
        char cur[128], song_key[128];
        snprintf(cur, sizeof cur, "%s", g_arr.name);
        snprintf(song_key, sizeof song_key, "%s", g_arr.song_key);
        unsigned arr_gen = g_arr_gen;
        pthread_mutex_unlock(&g_state_lock);

        if (!key[0]) {
            usleep(200000);
            continue;
        }
        // A timer the play record confirmed can go (unreadable: a copy that was freed, as seen in
        // Learn & Play within a second): check against the play record again.
        if (!confirmed && checked_gen == arr_gen) checked_gen = 0;
        // Look for the selected arrangement only after the game loads a song (picking another
        // arrangement loads the song again), or the app comes back: every second for up to 2
        // minutes, until found. Narrow scans (cheap) first; every fifth try covers everything.
        double t = now_s();
        if (song_gen != seen_song_gen && song_gen != tries_gen) tries_gen = song_gen, tries = 0;
        double since = loaded_at > resumed_at ? loaded_at : resumed_at;
        if (song_gen != seen_song_gen && t - since < 120 && t - last_arr_check >= 1) {
            last_arr_check = t;
            char name[128];
            if (g_lp) {  // the game opened its .sng: no scan
                pthread_mutex_lock(&g_state_lock);
                snprintf(name, sizeof name, "%s", g_lp_selected_gen == song_gen ? g_lp_selected : "");
                pthread_mutex_unlock(&g_state_lock);
            } else {
                selected_arrangement(buf, key, tries++ % 5 != 4, name, sizeof name);
            }
            if (name[0] && (song_gen != seen_song_gen || strcmp(name, cur))) {
                pthread_mutex_lock(&g_state_lock);
                const arrangement *a = NULL;
                for (int i = 0; g_song && i < g_song->narr; i++)
                    if (!strcasecmp(g_song->arr[i].name, name)) a = &g_song->arr[i];
                if (a && g_song_gen == song_gen) {
                    g_arr = *a;
                    build_parts(g_song, g_parts, sizeof g_parts);
                    g_have_arr = 1;
                    g_arr_gen++;
                    arr_gen = g_arr_gen;
                    seen_song_gen = song_gen;
                    have = 1;
                    // The song timer is one object for the whole game session: a confirmed one stays.
                    if (!g_confirmed) g_npool = 0;
                    g_nbanners = 0;
                    changes = a->nch;
                    snprintf(song_key, sizeof song_key, "%s", a->song_key);
                    selected_at = now_s();
                }
                pthread_mutex_unlock(&g_state_lock);
                if (a) {
                    logline("selected arrangement %s", name);
                } else {
                    logline("selected arrangement %s is not in the loaded song", name);
                }
            }
        }
        // Each song: check the timer against the game's play record, every 3 s from when the
        // arrangement is picked until the song plays (up to 10 minutes), and every 2 s on hold.
        t = now_s();
        if (have && song_gen == seen_song_gen && song_key[0] &&
            ((checked_gen != arr_gen && t - selected_at < 600) || hold) && t - last_play_check >= (hold ? 2 : 3)) {
            last_play_check = t;
            int r = play_check(buf, bs, ps, arr_gen, song_key);
            if (r == 1) checked_gen = arr_gen;
            if (r < 0) live_gen = arr_gen, live_at = now_s();
            // On hold, a live record of this song lets tone changes go on. With none in 5 checks
            // (one of them a full scan) while the timer ran 10 s on from where it went back,
            // another song is playing: one whose files the game didn't read now (a song played
            // earlier, or the same song in two archives), so there is nothing to follow.
            double v = 0, from = 0;
            int released = 0, dropped = 0;
            pthread_mutex_lock(&g_state_lock);
            if (hold && g_hold && g_arr_gen == arr_gen) {
                if (r != 0) {
                    g_hold = 0, released = 1;
                } else if (g_confirmed && g_hold_from >= 0 && read_timer(g_timer, &v) && ++g_hold_misses >= 5 &&
                           v - g_hold_from >= 10) {
                    g_hold = 0, g_have_arr = 0, dropped = 1, from = g_hold_from;
                }
            }
            confirmed = g_confirmed;
            pthread_mutex_unlock(&g_state_lock);
            if (released) logline("play record shows %s playing; tone changes go on", song_key);
            if (dropped) {
                logline("no live play record of %s while the song timer ran from %.2f to %.2f s: another song is "
                        "playing, loaded unseen; no tone changes until the game loads a song",
                        song_key, from, v);
                continue;
            }
        }
        // The rate search fills the candidate pool: for arrangements with tone changes (a banner
        // or the play record confirms), and for others while the play record shows the song
        // playing without a matching candidate.
        int playing = live_gen == arr_gen && now_s() - live_at < 30;
        if (have && !confirmed && (changes > 0 || playing) && song_gen == seen_song_gen) {
            timer_search(buf, arr_gen);
            continue;
        }
        usleep(500000);
    }
    return NULL;
}

// ================================================================ banner watch

// New copies of "<Song> - " in memory are the game's tone banners. The addresses already seen
// go in an open-addressing table; at half full it starts over with a new first scan (a full table
// would make the lookup loop forever).
#ifndef SEEN_CAP
#define SEEN_CAP (1 << 16)
#endif
_Static_assert(SEEN_CAP >= 64 && (SEEN_CAP & (SEEN_CAP - 1)) == 0, "SEEN_CAP: a power of two");

// Banner scan: every copy of the pattern goes in the seen table as the scan finds it, and only
// copies not seen before go in bs->hits (up to 300 per scan; none in a first scan, which notes
// what is there already). So neither the first scan nor a later one is limited to the first
// 300 copies in memory: an old copy is never taken for a new banner, nor a new banner missed.
typedef struct { banner_search *bs; uint64_t *seen; unsigned nseen; int first; } banner_scan;

static int find_new_banners(uint64_t base, const uint8_t *d, size_t len, void *ctx) {
    banner_scan *b = ctx;
    banner_search *bs = b->bs;
    const uint8_t *p = d, *end = d + len;
    while (p < end && (p = memmem(p, (size_t)(end - p), bs->pat, bs->plen))) {
        if (b->nseen >= SEEN_CAP - 1) return 0;  // a free slot ends every lookup; starts over next round
        uint64_t a = base + (uint64_t)(p - d);
        size_t h = (size_t)((a >> 3) * 0x9E3779B97F4A7C15ULL) & (SEEN_CAP - 1);
        while (b->seen[h] && b->seen[h] != a) h = (h + 1) & (SEEN_CAP - 1);
        if (!b->seen[h]) {
            b->seen[h] = a;
            b->nseen++;
            if (!b->first && bs->n < 300) bs->hits[bs->n++] = a;
        }
        p++;
    }
    return 1;
}

static void *banner_watch(void *arg) {
    (void)arg;
    cpu_register(CPU_BANNERS);
    uint8_t *buf = own_alloc(CHUNK);
    uint64_t *seen = own_alloc(SEEN_CAP * 8);
    banner_search *bs = own_alloc(sizeof *bs);  // the pattern lives in our tagged memory
    banner_scan b = {bs, seen, 0, 1};
    unsigned gen = 0, count = 0;
    int nchanges = 0;
    static float changes[MAX_CHANGES];  // change times of the arrangement (in our image: not scanned)
    static rangeset where;              // where banners turned up
    double last_scan = 0, last_banner = 0;
    int fallback_done = -1;  // the last change whose banner a full scan looked for
    for (;;) {
        // Scans only while the app listens. Back from that, memory has changed: start over.
        if (!listener_present()) {
            gen = 0;
            usleep(1000000);
            continue;
        }
        pthread_mutex_lock(&g_state_lock);
        int have = g_have_arr, confirmed = g_confirmed;
        unsigned arr_gen = g_arr_gen;
        uint64_t timer = g_timer;
        int npool = g_npool;
        uint64_t pool[POOL];
        memcpy(pool, g_pool, sizeof pool);
        if (have && arr_gen != gen) {
            snprintf(bs->pat, sizeof bs->pat, "%s - ", g_arr.song);
            bs->plen = strlen(bs->pat);
            nchanges = g_arr.nch;
            for (int i = 0; i < nchanges; i++) changes[i] = g_arr.ch[i].time;
        }
        pthread_mutex_unlock(&g_state_lock);
        if (!have || bs->plen <= 3) {
            usleep(500000);
            continue;
        }
        if (arr_gen != gen) {
            gen = arr_gen;
            memset(seen, 0, SEEN_CAP * 8);
            b.first = 1;
            b.nseen = 0;
            count = 0;
        }
        if (b.nseen >= SEEN_CAP / 2) {
            logline("banner watch: %u addresses seen; starting over", b.nseen);
            memset(seen, 0, SEEN_CAP * 8);
            b.first = 1;
            b.nseen = 0;
        }
        // With a confirmed timer, banners only double-check it: scan just after each tone change
        // (when the game creates the banner), plus every 15 s in case the timer is wrong. These
        // scans read only where banners turned up before; if a change's banner hasn't turned up
        // there by 2 s after it, one full scan looks for it.
        int full = b.first;
        // Before that, a banner confirms the timer only if one of the candidates is near its
        // change (as the tracker matches them), so scan only while one is: none before the rate
        // search finds candidates, and none for an arrangement without tone changes.
        if (!confirmed && !b.first) {
            int near = 0;
            double v;
            for (int c = 0; c < npool && !near; c++)
                if (read_timer(pool[c], &v))
                    for (int i = 0; i < nchanges && !near; i++) near = v - changes[i] >= -0.5 && v - changes[i] <= 5.0;
            if (!near) {
                usleep(250000);
                continue;
            }
        }
        if (confirmed && !b.first) {
            double v = 0, t = now_s();
            int due = t - last_scan >= 15, change = -1;
            if (read_timer(timer, &v))
                for (int i = 0; i < nchanges && change < 0; i++)
                    if (v - changes[i] >= 0.3 && v - changes[i] <= 3.0) change = i, due = 1;
            if (!due || t - last_scan < 1) {
                usleep(250000);
                continue;
            }
            if (change >= 0 && v - changes[change] >= 2.0 && change != fallback_done &&
                t - last_banner > v - changes[change]) {
                full = 1, fallback_done = change;
                logline("banner watch: no banner where they were before, %.1f s after the change at %.1f s; "
                        "full scan", v - changes[change], changes[change]);
            }
        }
        last_scan = now_s();
        // The first scan of a song notes what is there already and covers everything, so later
        // narrow scans never mistake an old copy for a new banner. Then only where banners turned
        // up (or, before any did, the learned tags), with a full scan every 10th time (about
        // every 5 s) until the timer is confirmed.
        if (!confirmed && count % 10 == 9) full = 1;
        count++;
        bs->n = 0;
        tagset tags;
        if (!full && where.n)
            scan_ranges(buf, &where, find_new_banners, &b);
        else
            scan(buf, full ? NULL : tags_for(TAGS_BANNER, &tags), find_new_banners, &b);
        double t = now_s();
        for (int i = 0; i < bs->n; i++) {  // copies not seen before
            uint64_t a = bs->hits[i];
            char text[128] = "";
            if (!safe_read(a, text, 96)) continue;
            text[96] = 0;
            if (strncmp(text, bs->pat, bs->plen)) continue;
            pthread_mutex_lock(&g_state_lock);
            if (g_arr_gen == gen && g_nbanners < PENDING) {
                g_banners[g_nbanners].seen = t;
                snprintf(g_banners[g_nbanners].text, sizeof g_banners[0].text, "%s", text + bs->plen);
                g_nbanners++;
            }
            pthread_mutex_unlock(&g_state_lock);
            logline("banner seen: \"%s\"", text + bs->plen);
            tags_learn(TAGS_BANNER, a);
            ranges_learn(&where, a);
            last_banner = t;
        }
        b.first = 0;
        usleep(500000);
    }
    return NULL;
}

// ================================================================ tracker: tones in real time

static void *tracker(void *arg) {
    (void)arg;
    unsigned gen = 0;
    arrangement *a = own_alloc(sizeof *a);
    banner pending[PENDING];
    int npending = 0;
    double last_beat = 0, prev = -1, prev_at = 0, behind = 0;
    uint64_t bytes_before = 0;
    static char parts[sizeof g_parts];  // in our image: never scanned
    for (;;) {
        usleep(50000);
        banner fresh[PENDING];
        int nfresh;
        pthread_mutex_lock(&g_state_lock);
        int have = g_have_arr;
        if (have && g_arr_gen != gen) {
            gen = g_arr_gen;
            *a = g_arr;
            memcpy(parts, g_parts, sizeof g_parts);
            npending = 0;
            g_last_slot = -1;
            g_last_tone[0] = 0;
            g_hold = g_confirmed, g_hold_from = -1, g_hold_misses = 0;
            prev = -1;
            pthread_mutex_unlock(&g_state_lock);
            emit_song(a, parts);
            emit_tone(a, 0, "song-start", -1);
            continue;
        }
        nfresh = g_nbanners;
        memcpy(fresh, g_banners, sizeof fresh);
        g_nbanners = 0;
        int confirmed = g_confirmed, hold = g_hold;
        uint64_t timer = g_timer;
        int npool = g_npool;
        uint64_t pool[POOL];
        memcpy(pool, g_pool, sizeof pool);
        pthread_mutex_unlock(&g_state_lock);

        // Heartbeat (and settings check) once a second.
        double now = now_s();
        if (now - last_beat >= 1) {
            last_beat = now;
            config_poll();
            double tv = -1;
            if (have && confirmed && !read_timer(timer, &tv)) tv = -1;
            emit_state(have && gen ? a : NULL, parts, confirmed, tv);
            if (have) cpu_log();
        }
        if (!have) continue;

        // With a confirmed timer, banners only verify it.
        if (confirmed && nfresh) {
            double v;
            for (int i = 0; i < nfresh; i++) {
                int slot = banner_slot(a, fresh[i].text);
                if (slot >= 0 && hold) {  // a banner of this song: it is the one playing
                    pthread_mutex_lock(&g_state_lock);
                    g_hold = 0;
                    pthread_mutex_unlock(&g_state_lock);
                    hold = 0;
                    logline("banner \"%s\" shows %s playing; tone changes go on", fresh[i].text, a->song_key);
                }
                if (slot < 0 || !read_timer(timer, &v)) continue;
                int ok = 0;
                for (double back = 0; back <= 5; back += 0.5)
                    ok |= !strcasecmp(tone_key(a, slot_at(a, v - back)), tone_key(a, slot));
                if (!ok) {
                    logline("banner \"%s\" disagrees with the song timer at %.2f s; searching again", fresh[i].text, v);
                    pthread_mutex_lock(&g_state_lock);
                    g_confirmed = 0;
                    g_timer = 0;
                    pthread_mutex_unlock(&g_state_lock);
                    emit_tone(a, slot, "banner", -1);
                    confirmed = 0;
                }
            }
            nfresh = 0;
        }
        if (!confirmed) {
            // Banners are the event source until a timer is confirmed, and they confirm it.
            for (int i = 0; i < nfresh; i++) {
                int slot = banner_slot(a, fresh[i].text);
                if (slot < 0) logline("banner \"%s\" matches no tone of %s", fresh[i].text, a->name);
                else if (strcasecmp(tone_key(a, slot), g_last_tone)) emit_tone(a, slot, "banner", -1);
                if (npending < PENDING) pending[npending++] = fresh[i];
            }
            double t = now_s();
            int k = 0;
            for (int i = 0; i < npending; i++)
                if (t - pending[i].seen < 60) pending[k++] = pending[i];
            npending = k;
            for (int i = 0; i < npending && !confirmed; i++) {
                double best_lag = 1e9, best_ct = 0;
                uint64_t best = 0;
                for (int c = 0; c < npool; c++) {
                    double v;
                    if (!read_timer(pool[c], &v)) continue;
                    for (int j = 0; j < a->nch; j++) {
                        // A change that changes nothing (an id past D the arrangement doesn't name), as in slot_at().
                        int slot = slot_of_change(a, a->ch[j].id);
                        if (slot < 0 || !banner_matches(pending[i].text, a, slot)) continue;
                        // Candidate's value when the banner was found, minus the change time.
                        double lag = v - (t - pending[i].seen) - a->ch[j].time;
                        if (lag >= -0.5 && lag <= 5.0 && (lag < 0 ? -lag : lag) < (best_lag < 0 ? -best_lag : best_lag))
                            best_lag = lag, best = pool[c], best_ct = a->ch[j].time;
                    }
                }
                if (best) {
                    pthread_mutex_lock(&g_state_lock);
                    g_timer = best;
                    g_confirmed = 1;
                    pthread_mutex_unlock(&g_state_lock);
                    logline("banner \"%s\": song timer is the double at %llx (change at %.1f s, lag %.2f s)",
                            pending[i].text, (unsigned long long)best, best_ct, best_lag);
                    tags_learn(TAGS_TIMER, best);
                    confirmed = 1;
                    timer = best;
                    npending = 0;
                }
            }
            if (!confirmed) continue;
        }

        double v;
        if (!read_timer(timer, &v)) {
            logline("song timer unreadable; searching again");
            pthread_mutex_lock(&g_state_lock);
            g_confirmed = 0;
            g_timer = 0;
            pthread_mutex_unlock(&g_state_lock);
            prev = -1;
            continue;
        }
        if (prev >= 0 && v < prev - 2) {
            pthread_mutex_lock(&g_state_lock);
            g_hold = 1, g_hold_from = v, g_hold_misses = 0;
            pthread_mutex_unlock(&g_state_lock);
            hold = 1;
            logline("song timer went back from %.2f to %.2f s; tone changes wait for the play record of %s", prev, v,
                    a->song_key);
        }
        // The song stalling: the timer losing time against the clock, then running on. Longer
        // than a few seconds is a pause or the song ending, and a slow tick of ours loses nothing.
        double at = now_s();
        uint64_t bytes = __atomic_load_n(&g_bytes_read, __ATOMIC_RELAXED);
        double lost = prev >= 0 && v >= prev - 2 ? at - prev_at - (v - prev) : 0;
        if (lost >= 0.03) {
            behind += lost;
        } else {
            if (behind >= 0.1 && behind < 3)
                logline("song stalled: the timer lost %.2f s at %.2f s; %.0f MB read meanwhile", behind, v,
                        (bytes - bytes_before) / 1e6);
            behind = 0, bytes_before = bytes;
        }
        prev = v, prev_at = at;
        if (hold) continue;
        int slot = slot_at(a, v + g_lead_ms / 1000.0);
        if (slot != g_last_slot) {
            if (strcasecmp(tone_key(a, slot), g_last_tone)) emit_tone(a, slot, "timer", v);  // same tone, other slot: no change
            g_last_slot = slot;
        }
    }
    return NULL;
}

// ================================================================ note statistics

// Only with overlay_enabled (for the app's RockSniffer-compatible stream overlays): the game's
// note-stats object (every mode) and Score Attack object exist while a song is played, both
// with the int32 111000 at +0xC. They are found by type pointer (freed copies keep the marker
// but lose the type pointer), looked for every 2 s while an arrangement is selected, and read
// 4 times a second until their type pointer goes.
// Where the fields are: the Mac image's layout, or Learn & Play's (4-byte type pointer, Windows offsets).
typedef struct {
    int ptr;                        // bytes of the type pointer at +0
    int marker;                     // the int32 111000
    int note;                       // note stats: hits, streak, ?, best streak, misses, miss streak (int32 each)
    int best_miss, perfect, late;   // Score Attack: best miss streak; perfect streak + hits; late streak + hits
    int phrases, phrase_streaks, best_phrase_streaks, score;  // score: then current and best multiplier
} stats_layout;
static const stats_layout MAC_STATS = {8, 0xC, 0x40, 0x64, 0x90, 0x98, 0xA0, 0xB0, 0xC0, 0x118};
static const stats_layout LP_STATS = {4, 0x8, 0x30, 0x48, 0x74, 0x7C, 0x84, 0x94, 0xA4, 0xE4};
static const stats_layout *g_stats = &MAC_STATS;

typedef struct { uint64_t want[2]; uint64_t hits[2][64]; int n[2]; } stats_search;

static int find_stats(uint64_t base, const uint8_t *d, size_t len, void *ctx) {
    stats_search *ss = ctx;
    const stats_layout *L = g_stats;
    for (size_t i = 0; i + (size_t)L->marker + 4 <= len; i += (size_t)L->ptr) {
        uint64_t v = 0;
        memcpy(&v, d + i, (size_t)L->ptr);
        for (int k = 0; k < 2; k++)
            if (v == ss->want[k] && ss->n[k] < 64) {
                int32_t mark;
                memcpy(&mark, d + i + L->marker, 4);
                if (mark == 111000) ss->hits[k][ss->n[k]++] = base + i;
            }
    }
    return 1;
}

// Whether the object at a is still alive (its type pointer and marker in place).
static int stats_alive(uint64_t a, uint64_t vtable) {
    const stats_layout *L = g_stats;
    uint8_t h[0x10];
    if (!a || !safe_read(a, h, (size_t)L->marker + 4)) return 0;
    uint64_t v = 0;
    int32_t mark;
    memcpy(&v, h, (size_t)L->ptr);
    memcpy(&mark, h + L->marker, 4);
    return v == vtable && mark == 111000;
}

static void add_ints(char *ev, size_t size, const char *name, const int32_t *v, int n) {
    char s[160];
    size_t at = (size_t)snprintf(s, sizeof s, ", \"%s\": [", name);
    for (int i = 0; i < n; i++) at += (size_t)snprintf(s + at, sizeof s - at, "%s%d", i ? ", " : "", v[i]);
    strlcat(s, "]", sizeof s);
    strlcat(ev, s, size);
}

// The stats event for the objects at note and sa (0 if not in Score Attack); 0 if unreadable.
static int emit_stats(uint64_t note, uint64_t sa) {
    const stats_layout *L = g_stats;
    int32_t n[8], q[0x128 / 4];
    if (!safe_read(note + L->note, n, sizeof n)) return 0;
    if (sa && !safe_read(sa, q, sizeof q)) sa = 0;
    char ev[1024];
    snprintf(ev, sizeof ev,
             "{\"event\": \"stats\", \"mode\": \"%s\", \"hits\": %d, \"misses\": %d, \"streak\": %d, "
             "\"best_streak\": %d, \"miss_streak\": %d",
             sa ? "sa" : "las", n[0], n[4], n[1], n[3], n[5]);
    pthread_mutex_lock(&g_state_lock);
    int confirmed = g_confirmed;
    uint64_t timer = g_timer;
    pthread_mutex_unlock(&g_state_lock);
    double tv;
    if (confirmed && read_timer(timer, &tv)) {
        char t[32];
        snprintf(t, sizeof t, ", \"time\": %.3f", tv);
        strlcat(ev, t, sizeof ev);
    }
    if (sa) {
        char x[256];
        snprintf(x, sizeof x,
                 ", \"best_miss_streak\": %d, \"perfect_streak\": %d, \"perfect_hits\": %d, \"late_streak\": %d, "
                 "\"late_hits\": %d, \"score\": %d, \"multiplier\": %d, \"best_multiplier\": %d",
                 q[L->best_miss / 4], q[L->perfect / 4], q[L->perfect / 4 + 1], q[L->late / 4], q[L->late / 4 + 1],
                 q[L->score / 4], q[L->score / 4 + 1], q[L->score / 4 + 2]);
        strlcat(ev, x, sizeof ev);
        add_ints(ev, sizeof ev, "phrases", &q[L->phrases / 4], 4);
        add_ints(ev, sizeof ev, "phrase_streaks", &q[L->phrase_streaks / 4], 4);
        add_ints(ev, sizeof ev, "best_phrase_streaks", &q[L->best_phrase_streaks / 4], 4);
    }
    strlcat(ev, "}", sizeof ev);
    send_event(ev, 0);
    return 1;
}

static void *stats_watch(void *arg) {
    (void)arg;
    wait_for_image();
    if (g_lp) g_stats = &LP_STATS;
    cpu_register(CPU_STATS);
    uint8_t *buf = own_alloc(CHUNK);
    stats_search *ss = own_alloc(sizeof *ss);
    uint64_t vt[2] = {NOTE_STATS_VTABLE + g_slide, SCORE_ATTACK_VTABLE + g_slide};
    if (g_lp) vt[0] = LP_NOTE_STATS_VTABLE, vt[1] = LP_SCORE_ATTACK_VTABLE;  // guest addresses, as stored
    uint64_t note = 0, sa = 0;
    double last_scan = 0;
    unsigned tries = 0;
    for (;;) {
        pthread_mutex_lock(&g_state_lock);
        int have = g_have_arr;
        pthread_mutex_unlock(&g_state_lock);
        if (!g_overlay || !have || !listener_present()) {
            if (note) send_event("{\"event\": \"stats\", \"live\": false}", 1);
            note = sa = 0;
            usleep(500000);
            continue;
        }
        if (note && !stats_alive(note, vt[0])) {
            logline("note statistics at %llx freed", (unsigned long long)note);
            send_event("{\"event\": \"stats\", \"live\": false}", 1);
            note = sa = 0;
        }
        if (sa && !stats_alive(sa, vt[1])) sa = 0;
        // Narrow scans every 2 s, a full one (everything, or nothing learned yet) at most every 10 s.
        double t = now_s();
        tagset tags;
        const tagset *only = tries % 5 != 4 ? tags_for(TAGS_STATS, &tags) : NULL;
        if (!note && t - last_scan >= (only ? 2 : 10)) {
            last_scan = t;
            tries++;
            ss->want[0] = vt[0], ss->want[1] = vt[1];
            ss->n[0] = ss->n[1] = 0;
            scan(buf, only, find_stats, ss);
            if (ss->n[0]) {
                // More than one: the newest object is most likely the last one allocated; keep
                // the one whose hits change if that ever matters (not seen so far).
                note = ss->hits[0][ss->n[0] - 1];
                sa = ss->n[1] ? ss->hits[1][ss->n[1] - 1] : 0;
                tags_learn(TAGS_STATS, note);
                if (sa) tags_learn(TAGS_STATS, sa);
                logline("note statistics at %llx (%d found)%s", (unsigned long long)note, ss->n[0],
                        sa ? ", Score Attack" : "");
            }
        }
        if (note && !emit_stats(note, sa)) note = sa = 0;
        usleep(note ? 250000 : 500000);
    }
    return NULL;
}

// ================================================================ start

static void find_images(void) {
    g_rc_slide = dlsym(RTLD_MAIN_ONLY, "rc_slide");
    for (uint32_t i = 0; !g_rc_slide && i < _dyld_image_count(); i++) {
        const struct mach_header *h = _dyld_get_image_header(i);
        if (h && h->filetype == MH_EXECUTE) {
            g_slide = (uint64_t)_dyld_get_image_vmaddr_slide(i);
            break;
        }
    }
    Dl_info info;
    if (dladdr((void *)find_images, &info) && info.dli_fbase) {
        const struct mach_header_64 *h = info.dli_fbase;
        const struct load_command *lc = (const void *)(h + 1);
        uint64_t text_vm = 0, lo = ~0ULL, hi = 0;
        for (uint32_t i = 0; i < h->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize)) {
            if (lc->cmd != LC_SEGMENT_64) continue;
            const struct segment_command_64 *sg = (const void *)lc;
            if (!strcmp(sg->segname, "__TEXT")) text_vm = sg->vmaddr;
            if (!strcmp(sg->segname, "__PAGEZERO")) continue;
            if (sg->vmaddr < lo) lo = sg->vmaddr;
            if (sg->vmaddr + sg->vmsize > hi) hi = sg->vmaddr + sg->vmsize;
        }
        uint64_t slide = (uint64_t)info.dli_fbase - text_vm;
        g_own_lo = lo + slide, g_own_hi = hi + slide;
    }
}

// A library of our name was loaded before this one (its constructor has run).
static int another_copy_loaded(void) {
    Dl_info info;
    if (!dladdr((void *)another_copy_loaded, &info)) return 0;
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const struct mach_header *h = _dyld_get_image_header(i);
        if (h == info.dli_fbase) return 0;
        const char *name = _dyld_get_image_name(i), *slash = name ? strrchr(name, '/') : NULL;
        if (slash && !strcmp(slash + 1, "librscompanion.dylib")) return 1;
    }
    return 0;
}

// ---------------------------------------------------------------- RS Re-ARMed hooks (game thread: cheap)

static int lp_on_open_file(rc_regs *c, void *user) {
    (void)user;
    const char *path = (const char *)(uintptr_t)RC_ARG1(c);
    if (!path) return 0;
    size_t n = strlen(path);
    if (n < 5 || n > 400 || strcasecmp(path + n - 4, ".sng")) return 0;
    const char *slash = strrchr(path, '\\'), *fwd = strrchr(path, '/');
    if (!slash || (fwd && fwd > slash)) slash = fwd;
    const char *name = slash ? slash + 1 : path;
    char base[160];
    snprintf(base, sizeof base, "%.*s", (int)(path + n - 4 - name), name);
    lp_enqueue(base);
    return 0;
}

// Logged: Play_ events (the song's own one, Play_<SongKey>, when it starts) and Stop_/Pause_/Resume_
// of the music, which tell in the log when the song plays.
static int lp_on_event(rc_regs *c, void *user) {
    (void)user;
    const char *ev = (const char *)(uintptr_t)RC_ARG0(c);
    if (!ev) return 0;
    char key[128] = "";
    pthread_mutex_lock(&g_state_lock);
    if (g_song && g_song->narr) snprintf(key, sizeof key, "%s", g_song->arr[0].song_key);
    pthread_mutex_unlock(&g_state_lock);
    if ((key[0] && !strncmp(ev, "Play_", 5) && !strcasecmp(ev + 5, key)) || !strcmp(ev, "Pause_TMusic") ||
        !strcmp(ev, "Resume_TMusic") || !strcmp(ev, "Stop_TMusic"))
        logline("the game posted %s", ev);
    return 0;
}

// RS Re-ARMed's mod interface: the hook that sees the game open a song's .sng, in both editions. Its Mac
// edition (1.15) no longer calls open and read through the game image's import slots, so the file
// calls patched there (patch_game_imports) see songs only in older versions.
static void rc_init(void) {
    const char *(*target)(void) = (const char *(*)(void))dlsym(RTLD_DEFAULT, "rc_target");
    int (*hook)(const char *, rc_pre_fn, void *, void *) =
        (int (*)(const char *, rc_pre_fn, void *, void *))dlsym(RTLD_DEFAULT, "rc_hook_add_name");
    if (!target) return;
    g_lp = !strcmp(target(), "win-x86");
    if (!g_lp && strcmp(target(), "mac-x64")) return;
    // The install's folder: RS_NATIVE_HOME (the Mac edition's launcher sets it; a test install has its own) or
    // LP_HOME (Learn & Play's), else the player's own under ~/Library/Application Support/RS Re-ARMed
    const char *e = g_lp ? getenv("LP_GAME_DIR") : NULL, *home = getenv(g_lp ? "LP_HOME" : "RS_NATIVE_HOME");
    char base[1024];
    if (home && *home) snprintf(base, sizeof base, "%s", home);
    else snprintf(base, sizeof base, "%s/Library/Application Support/RS Re-ARMed%s", getenv("HOME"), g_lp ? "/learn-play" : "");
    char file[1100];
    snprintf(file, sizeof file, "%s/game-dir", base);
    FILE *f = e && *e ? NULL : fopen(file, "r");
    if (e && *e) snprintf(g_lp_game_dir, sizeof g_lp_game_dir, "%s", e);
    else if (f && fgets(g_lp_game_dir, sizeof g_lp_game_dir, f)) g_lp_game_dir[strcspn(g_lp_game_dir, "\r\n")] = 0;
    if (f) fclose(f);
    if (!g_lp_game_dir[0]) snprintf(g_lp_game_dir, sizeof g_lp_game_dir, "%s/game", base);
    if (!hook || hook("frontend_open_file", lp_on_open_file, NULL, NULL))
        logline(g_lp ? "Learn & Play: no frontend_open_file hook point: songs won't be seen"
                     : "RS Re-ARMed: no frontend_open_file hook point: songs are seen only by the game's file calls");
    else if (!g_lp && (g_open_hook = 1))
        logline("RS Re-ARMed: songs are seen as the game opens their .sng (game folder %s)", g_lp_game_dir);
    if (g_lp && hook && hook("ak_post_event_name", lp_on_event, NULL, NULL))
        logline("Learn & Play: no ak_post_event_name hook point");
}

__attribute__((constructor)) static void init(void) {
    char dir[1024];
    if (!data_dir(dir, sizeof dir)) return;
    // One copy per process: an RS Re-ARMed with both an old install (a load command) and the
    // library in its mods folder would otherwise run two.
    if (another_copy_loaded()) return;
    log_open(dir, "rscompanion.log");
    find_images();
    if (g_rc_slide) rc_init();
    if (g_lp)
        logline("rscompanion prototype loaded (pid %d, RS Re-ARMed Learn & Play, game folder %s)", getpid(), g_lp_game_dir);
    else if (g_rc_slide)
        logline("rscompanion prototype loaded (pid %d, RS Re-ARMed)", getpid());
    else
        logline("rscompanion prototype loaded (pid %d, image slide 0x%llx)", getpid(), (unsigned long long)g_slide);
    // Learn & Play's memory is laid out apart from the Mac game's: its own file of what was learned
    snprintf(g_tags_file, sizeof g_tags_file, "%s/rscompanion_tags%s.txt", dir, g_lp ? "_lp" : "");
    snprintf(g_config_file, sizeof g_config_file, "%s/rscompanion.json", dir);
    config_poll();
    logline("lead time %d ms; events to %s/events.sock", g_lead_ms, dir);
    events_open(dir);
    tags_load();
    for (int k = 0; k < NTAGS; k++) {
        char s[1024];
        tags_str(&g_tags[k], s, sizeof s);
        logline("known memory tags for %s:%s", TAG_NAMES[k], s[0] ? s : " (none yet: first scans cover everything)");
    }
    pthread_t th;
    void *(*threads[])(void *) = {worker, searcher, banner_watch, tracker, stats_watch, patch_game_imports};
    for (size_t i = 0; i < sizeof threads / sizeof threads[0]; i++)
        if (pthread_create(&th, NULL, threads[i], NULL) == 0) pthread_detach(th);
}
