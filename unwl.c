#include <systemd/sd-bus.h>
#include <libevdev/libevdev-uinput.h>
#include <png.h>
#include <sys/mman.h>
#include <poll.h>
#include <glob.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <math.h>
#include <time.h>

#define KW "org.kde.KWin"
#define KS "org.kde.kwin.Scripting"
/* JS prelude: L = normal windows/dialogs whose caption or class contains the pattern (case-insensitive) */
#define WSEL "function m(w){var p=%s.toLowerCase();return(w.normalWindow||w.dialog)&&(String(w.caption).toLowerCase().indexOf(p)>=0||String(w.resourceClass).toLowerCase().indexOf(p)>=0)}var L=workspace.windowList().filter(m);"

static uint64_t *P;
static struct libevdev_uinput *U;
static int done, capture, held;
/* per key: bus name of the command holding it temporarily, so it can be released if that command dies */
static char own[KEY_CNT][64];
static char cb[65536];
static size_t cl;

static const char Q[] =
"import QtQuick\nimport org.kde.kwin\n"
"Item{id:r;property string l\n"
"Timer{interval:8;running:true;repeat:true;onTriggered:{var p=Workspace.cursorPos,s=Math.round(p.x)+' '+Math.round(p.y);if(s!==r.l){r.l=s;c.arguments=[s];c.call()}}}\n"
"DBusCall{id:c;service:'org.unwl';path:'/';dbusInterface:'org.unwl';method:'p'}}\n";

static int pmap(int w)
{
    char b[128];
    snprintf(b, sizeof b, "%s/unwl", getenv("XDG_RUNTIME_DIR"));
    int f = open(b, w ? O_RDWR | O_CREAT : O_RDONLY, 0600);
    if (f < 0 || (w && ftruncate(f, 8))) return -1;
    P = mmap(0, 8, w ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, f, 0);
    close(f);
    return P == MAP_FAILED ? -1 : 0;
}

static void pos(int *x, int *y)
{
    uint64_t v = __atomic_load_n(P, __ATOMIC_RELAXED);
    *x = (int32_t)v;
    *y = (int32_t)(v >> 32);
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* whole string must be an integer */
static int num(const char *s, int *out)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (end == s || *end || errno || v < -INT_MAX || v > INT_MAX) return -1;
    *out = v;
    return 0;
}

static int bad(const char *what, const char *s)
{
    fprintf(stderr, "unwl: invalid %s '%s'\n", what, s);
    return 2;
}

/* delay Ctrl+C and friends while keys or buttons are held, so they always get released */
static void guard(int on)
{
    sigset_t s;
    held = on;
    sigemptyset(&s);
    sigaddset(&s, SIGINT);
    sigaddset(&s, SIGTERM);
    sigaddset(&s, SIGHUP);
    sigprocmask(on ? SIG_BLOCK : SIG_UNBLOCK, &s, NULL);
}

static int stopped(void)
{
    sigset_t s;
    sigpending(&s);
    return sigismember(&s, SIGINT) || sigismember(&s, SIGTERM) || sigismember(&s, SIGHUP);
}

static int mp(sd_bus_message *m, void *u, sd_bus_error *e)
{
    const char *s;
    int x, y;
    if (!P || sd_bus_message_read(m, "s", &s) < 0 || sscanf(s, "%d %d", &x, &y) != 2) return -EINVAL;
    __atomic_store_n(P, (uint32_t)x | (uint64_t)(uint32_t)y << 32, __ATOMIC_RELAXED);
    return sd_bus_reply_method_return(m, NULL);
}

static int me(sd_bus_message *m, void *u, sd_bus_error *e)
{
    const char *s;
    char b[256], *k, *v, *sp;
    if (!U || sd_bus_message_read(m, "s", &s) < 0) return -EINVAL;
    struct { int t, c, v; } q[128];
    int i, len = 0;
    if (snprintf(b, sizeof b, "%s", s) >= (int)sizeof b) return -E2BIG;
    for (k = strtok_r(b, " ", &sp); k; k = strtok_r(NULL, " ", &sp)) {
        int t = EV_KEY, c = libevdev_event_code_from_name(t, k);
        if (c < 0) c = libevdev_event_code_from_name(t = EV_REL, k);
        if (c < 0 || !(v = strtok_r(NULL, " ", &sp)) || num(v, &q[len].v)) return -EINVAL;
        q[len].t = t;
        q[len++].c = c;
    }
    int temp = !strcmp(sd_bus_message_get_member(m), "t");
    for (i = 0; i < len; i++) {
        libevdev_uinput_write_event(U, q[i].t, q[i].c, q[i].v);
        if (q[i].t == EV_KEY && q[i].c < KEY_CNT)
            snprintf(own[q[i].c], sizeof *own, "%s", temp && q[i].v ? sd_bus_message_get_sender(m) : "");
    }
    libevdev_uinput_write_event(U, EV_SYN, SYN_REPORT, 0);
    return sd_bus_reply_method_return(m, NULL);
}

/* a command left the bus (even by SIGKILL): release whatever it still held */
static int gone(sd_bus_message *m, void *u, sd_bus_error *e)
{
    const char *name, *from, *to;
    int c, n = 0;
    if (sd_bus_message_read(m, "sss", &name, &from, &to) < 0 || *to || !U) return 0;
    for (c = 0; c < KEY_CNT; c++)
        if (*own[c] && !strcmp(own[c], name)) {
            libevdev_uinput_write_event(U, EV_KEY, c, 0);
            *own[c] = 0;
            n++;
        }
    if (n) libevdev_uinput_write_event(U, EV_SYN, SYN_REPORT, 0);
    return 0;
}

static int mo(sd_bus_message *m, void *u, sd_bus_error *e)
{
    const char *s;
    if (sd_bus_message_read(m, "s", &s) < 0) return -EINVAL;
    if (capture) {
        int k = snprintf(cb + cl, sizeof cb - cl, "%s\n", s);
        cl = k < 0 || cl + k >= sizeof cb ? sizeof cb - 1 : cl + k;
    } else puts(s);
    return sd_bus_reply_method_return(m, NULL);
}

static int md(sd_bus_message *m, void *u, sd_bus_error *e)
{
    done = 1;
    return sd_bus_reply_method_return(m, NULL);
}

static int ms(sd_bus_message *m, void *u, sd_bus_error *e)
{
    return sd_bus_reply_method_return(m, "b", U != NULL);
}

static const sd_bus_vtable V[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("p", "s", "", mp, 0),
    SD_BUS_METHOD("e", "s", "", me, 0),
    SD_BUS_METHOD("t", "s", "", me, 0),
    SD_BUS_METHOD("o", "s", "", mo, 0),
    SD_BUS_METHOD("d", "", "", md, 0),
    SD_BUS_METHOD("s", "", "b", ms, 0),
    SD_BUS_VTABLE_END
};

static int ev(sd_bus *b, const char *s)
{
    sd_bus_error e = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(b, "org.unwl", "/", "org.unwl", held ? "t" : "e", &e, NULL, "s", s);
    if (r < 0) fprintf(stderr, "unwl: %s\n", e.message ?: strerror(-r));
    sd_bus_error_free(&e);
    return r;
}

static int kload(sd_bus *b, const char *f, const char *n, int decl)
{
    sd_bus_message *r = NULL;
    char p[48];
    int id = -1;
    sd_bus_call_method(b, KW, "/Scripting", KS, "unloadScript", NULL, NULL, "s", n);
    if (sd_bus_call_method(b, KW, "/Scripting", KS, decl ? "loadDeclarativeScript" : "loadScript", NULL, &r, "ss", f, n) < 0) return -1;
    sd_bus_message_read(r, "i", &id);
    sd_bus_message_unref(r);
    if (id < 0) return -1;
    snprintf(p, sizeof p, "/Scripting/Script%d", id);
    return sd_bus_call_method(b, KW, p, "org.kde.kwin.Script", "run", NULL, NULL, NULL);
}

static void mk(sd_bus *b)
{
    int r, c, i;
    const char *dn, *n;
    char p[96];
    struct libevdev *d = libevdev_new();
    libevdev_set_name(d, "unwl");
    for (c = 1; c < 0x113; c++) libevdev_enable_event_code(d, EV_KEY, c, NULL);
    libevdev_enable_event_code(d, EV_REL, REL_X, NULL);
    libevdev_enable_event_code(d, EV_REL, REL_Y, NULL);
    libevdev_enable_event_code(d, EV_REL, REL_HWHEEL, NULL);
    libevdev_enable_event_code(d, EV_REL, REL_WHEEL, NULL);
    r = libevdev_uinput_create_from_device(d, LIBEVDEV_UINPUT_OPEN_MANAGED, &U);
    libevdev_free(d);
    if (r < 0) {
        U = NULL;
        fprintf(stderr, "unwl: uinput unavailable (%s): injection disabled\n", strerror(-r));
        return;
    }
    dn = libevdev_uinput_get_devnode(U);
    if (!dn || !(n = strrchr(dn, '/'))) return;
    n++;
    snprintf(p, sizeof p, "/org/kde/KWin/InputDevice/%s", n);
    for (i = 0; i < 30; i++, usleep(100000))
        if (sd_bus_set_property(b, KW, p, "org.kde.KWin.InputDevice", "pointerAccelerationProfileFlat", NULL, "b", 1) >= 0) return;
}

static int daemon_(sd_bus *b)
{
    char f[128];
    FILE *o;
    int i;
    if (pmap(1) || sd_bus_add_object_vtable(b, NULL, "/", "org.unwl", V, NULL) < 0 || sd_bus_request_name(b, "org.unwl", 0) < 0 ||
        sd_bus_match_signal(b, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameOwnerChanged", gone, NULL) < 0) {
        fprintf(stderr, "unwl: cannot start (already running?)\n");
        return 1;
    }
    snprintf(f, sizeof f, "%s/unwl.qml", getenv("XDG_RUNTIME_DIR"));
    if (!(o = fopen(f, "w"))) return 1;
    fputs(Q, o);
    fclose(o);
    for (i = 0; i < 50 && kload(b, f, "unwl", 1) < 0; i++) usleep(100000);
    if (i == 50) fprintf(stderr, "unwl: KWin script failed to load\n");
    mk(b);
    for (;;) {
        int r = sd_bus_process(b, NULL);
        if (r < 0) return 1;
        if (r == 0) sd_bus_wait(b, UINT64_MAX);
    }
}

static int mv(sd_bus *b, int tx, int ty)
{
    int x, y, px, py, dx, dy, i;
    double gx = 1, gy = 1;
    char s[64];
    pos(&x, &y);
    for (i = 0; i < 16 && (x != tx || y != ty) && !stopped(); i++) {
        dx = lround((tx - x) / gx);
        dy = lround((ty - y) / gy);
        if (!dx && x != tx) dx = tx > x ? 1 : -1;
        if (!dy && y != ty) dy = ty > y ? 1 : -1;
        snprintf(s, sizeof s, "REL_X %d REL_Y %d", dx, dy);
        if (ev(b, s) < 0) return 1;
        usleep(12000);
        px = x;
        py = y;
        pos(&x, &y);
        if (dx && (x - px) * dx > 0) gx = (double)(x - px) / dx;
        if (dy && (y - py) * dy > 0) gy = (double)(y - py) / dy;
    }
    if (x == tx && y == ty) return 0;
    fprintf(stderr, "unwl: stopped at %d %d\n", x, y);
    return 1;
}

/* "ctrl+shift+t" -> press string d ("KEY_CTRL 1 ...") and release string u (reverse order) */
static int combo(char *k, char *d, char *u, size_t sz)
{
    char n[64], t[320], *s;
    *d = *u = 0;
    static const char *al[][2] = {{"ctrl", "leftctrl"}, {"control", "leftctrl"}, {"shift", "leftshift"}, {"alt", "leftalt"},
        {"altgr", "rightalt"}, {"super", "leftmeta"}, {"meta", "leftmeta"}, {"win", "leftmeta"}, {"del", "delete"}, {"return", "enter"}};
    for (s = strtok(k, "+"); s; s = strtok(NULL, "+")) {
        for (size_t i = 0; i < sizeof al / sizeof *al; i++)
            if (!strcasecmp(s, al[i][0])) s = (char *)al[i][1];
        snprintf(n, sizeof n, strncasecmp(s, "KEY_", 4) && strncasecmp(s, "BTN_", 4) ? "KEY_%s" : "%s", s);
        for (char *q = n; *q; q++) *q = toupper((unsigned char)*q);
        if (strlen(d) + strlen(n) + 3 >= sz) return fprintf(stderr, "unwl: key combo too long\n"), 1;
        snprintf(t, sizeof t, "%s%s 1 ", d, n);
        strcpy(d, t);
        snprintf(t, sizeof t, "%s 0 %s", n, u);
        strcpy(u, t);
    }
    if (!*d) return fprintf(stderr, "unwl: no key given\n"), 1;
    return 0;
}

static int key(sd_bus *b, char *k)
{
    char d[256], u[256];
    int r;
    if (combo(k, d, u, sizeof d)) return 1;
    guard(1);
    r = ev(b, d) < 0;
    usleep(15000);
    r |= ev(b, u) < 0;
    guard(0);
    return r;
}

static int hold(sd_bus *b, char *k, int down)
{
    char d[256], u[256];
    return combo(k, d, u, sizeof d) || ev(b, down ? d : u) < 0;
}

/* US layout: key name for a character, *sh set when Shift is needed */
static const char *chname(unsigned char ch, int *sh)
{
    static const char a[] = "1234567890-=[]\\;',./`", s[] = "!@#$%^&*()_+{}|:\"<>?~";
    static const char *nm[] = {"KEY_1", "KEY_2", "KEY_3", "KEY_4", "KEY_5", "KEY_6", "KEY_7", "KEY_8", "KEY_9", "KEY_0",
        "KEY_MINUS", "KEY_EQUAL", "KEY_LEFTBRACE", "KEY_RIGHTBRACE", "KEY_BACKSLASH", "KEY_SEMICOLON",
        "KEY_APOSTROPHE", "KEY_COMMA", "KEY_DOT", "KEY_SLASH", "KEY_GRAVE"};
    static char l[8];
    const char *p;
    *sh = 0;
    if (!ch) return NULL;
    if ((p = strchr(a, ch))) return nm[p - a];
    if ((p = strchr(s, ch))) return *sh = 1, nm[p - s];
    if (isalpha(ch)) {
        *sh = !!isupper(ch);
        snprintf(l, sizeof l, "KEY_%c", toupper(ch));
        return l;
    }
    return ch == ' ' ? "KEY_SPACE" : ch == '\n' ? "KEY_ENTER" : ch == '\t' ? "KEY_TAB" : NULL;
}

static int type(sd_bus *b, const char *t)
{
    char s[64];
    const char *k;
    int sh;
    for (const char *p = t; *p; p++)
        if (!chname(*p, &sh)) return fprintf(stderr, "unwl: cannot type character 0x%02x\n", (unsigned char)*p), 1;
    guard(1);
    for (; *t && !stopped(); t++) {
        k = chname(*t, &sh);
        snprintf(s, sizeof s, sh ? "KEY_LEFTSHIFT 1 %s 1" : "%s 1", k);
        if (ev(b, s) < 0) break;
        usleep(8000);
        snprintf(s, sizeof s, sh ? "%s 0 KEY_LEFTSHIFT 0" : "%s 0", k);
        if (ev(b, s) < 0) break;
        usleep(8000);
    }
    guard(0);
    return *t != 0;
}

static int scroll(sd_bus *b, int n, int h)
{
    char s[32];
    snprintf(s, sizeof s, "%s %d", h ? "REL_HWHEEL" : "REL_WHEEL", n < 0 ? -1 : 1);
    for (int i = abs(n); i--; usleep(10000))
        if (ev(b, s) < 0) return 1;
    return 0;
}

static const char *btn(const char *n)
{
    if (!strcmp(n, "l") || !strcmp(n, "left")) return "BTN_LEFT";
    if (!strcmp(n, "r") || !strcmp(n, "right")) return "BTN_RIGHT";
    if (!strcmp(n, "m") || !strcmp(n, "middle")) return "BTN_MIDDLE";
    return NULL;
}

static int click(sd_bus *b, const char *name)
{
    const char *n = btn(name);
    char s[32];
    int r;
    if (!n) return bad("button", name);
    guard(1);
    snprintf(s, sizeof s, "%s 1", n);
    r = ev(b, s) < 0;
    usleep(20000);
    snprintf(s, sizeof s, "%s 0", n);
    r |= ev(b, s) < 0;
    guard(0);
    return r;
}

static int drag(sd_bus *b, const char *n, const int *p)
{
    char s[32];
    int r = 1;
    guard(1);
    if (!mv(b, p[0], p[1]) && !stopped()) {
        snprintf(s, sizeof s, "%s 1", n);
        if (ev(b, s) >= 0) {
            usleep(50000);
            r = mv(b, p[2], p[3]);
            usleep(50000);
            snprintf(s, sizeof s, "%s 0", n);
            if (ev(b, s) < 0) r = 1;
        }
    }
    guard(0);
    return r;
}

static int watch(void)
{
    struct pollfd p[64];
    struct input_event e;
    glob_t g;
    int n = 0, ok = !pmap(0), x = 0, y = 0, i;
    size_t j;
    glob("/dev/input/event*", 0, NULL, &g);
    for (j = 0; j < g.gl_pathc && n < 64; j++) {
        int f = open(g.gl_pathv[j], O_RDONLY | O_NONBLOCK);
        if (f >= 0) p[n++] = (struct pollfd){f, POLLIN, 0};
    }
    globfree(&g);
    if (!n) return fprintf(stderr, "unwl: no readable /dev/input/event* (join the input group)\n"), 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (;;) {
        if (poll(p, n, -1) < 0) {
            if (errno == EINTR) continue;
            return 1;
        }
        for (i = 0; i < n; i++) {
            while (read(p[i].fd, &e, sizeof e) == sizeof e)
                if (e.type == EV_KEY && e.value < 2) {
                    if (ok) pos(&x, &y);
                    printf("%s %d %d %d\n", libevdev_event_code_get_name(EV_KEY, e.code) ?: "?", e.value, x, y);
                }
            if (p[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(p[i].fd);
                p[i--] = p[--n];
            }
        }
        if (!n) return fprintf(stderr, "unwl: all input devices gone\n"), 1;
    }
}

static int alive(sd_bus *b)
{
    if (sd_bus_get_name_creds(b, "org.unwl", 0, NULL) >= 0 && !pmap(0)) return 1;
    fprintf(stderr, "unwl: daemon not running\n");
    return 0;
}

static int status(sd_bus *b)
{
    sd_bus_message *r = NULL;
    glob_t g;
    size_t j, rd = 0;
    int inj = -1, x, y, f;
    if (alive(b)) {
        pos(&x, &y);
        printf("daemon:    running, cursor at %d %d\n", x, y);
        if (sd_bus_call_method(b, "org.unwl", "/", "org.unwl", "s", NULL, &r, NULL) >= 0 && sd_bus_message_read(r, "b", &inj) >= 0)
            printf("injection: %s\n", inj ? "working" : "disabled (no uinput access)");
        else
            printf("injection: unknown (restart the daemon to get the new version)\n");
        sd_bus_message_unref(r);
    }
    glob("/dev/input/event*", 0, NULL, &g);
    for (j = 0; j < g.gl_pathc; j++)
        if ((f = open(g.gl_pathv[j], O_RDONLY | O_NONBLOCK)) >= 0) rd++, close(f);
    printf("watch:     %zu of %zu input devices readable\n", rd, g.gl_pathc);
    globfree(&g);
    return inj != 1;
}

static int jsrun(sd_bus *b, const char *code)
{
    static int reg, seq;
    char f[128], n[48];
    const char *me_;
    FILE *o;
    int i;
    snprintf(n, sizeof n, "unwl%d_%d", getpid(), seq++);
    snprintf(f, sizeof f, "%s/%s.js", getenv("XDG_RUNTIME_DIR"), n);
    sd_bus_get_unique_name(b, &me_);
    if (!(o = fopen(f, "w"))) return 1;
    fprintf(o, "function out(s){callDBus('%s','/','org.unwl','o',String(s))}try{", me_);
    fputs(code, o);
    fprintf(o, "\n}catch(e){out(e)}callDBus('%s','/','org.unwl','d')\n", me_);
    fclose(o);
    if (!reg) reg = sd_bus_add_object_vtable(b, NULL, "/", "org.unwl", V, NULL) >= 0;
    done = 0;
    if (kload(b, f, n, 0) < 0) {
        unlink(f);
        return fprintf(stderr, "unwl: KWin refused the script\n"), 1;
    }
    for (i = 0; i < 300 && !done; i++) {
        while (!done && sd_bus_process(b, NULL) > 0);
        if (!done) sd_bus_wait(b, 10000);
    }
    sd_bus_call_method(b, KW, "/Scripting", KS, "unloadScript", NULL, NULL, "s", n);
    unlink(f);
    fflush(stdout);
    if (!done) fprintf(stderr, "unwl: script gave no answer (journalctl --user -b -g kwin)\n");
    return !done;
}

/* quote s as a JS string literal */
static int jsq(char *o, size_t n, const char *s)
{
    size_t i = 0;
    o[i++] = '\'';
    for (; *s; s++) {
        unsigned char ch = *s;
        if (i + 6 >= n) return -1;
        if (ch == '\\' || ch == '\'') o[i++] = '\\', o[i++] = ch;
        else if (ch < 0x20) i += sprintf(o + i, "\\x%02x", ch);
        else o[i++] = ch;
    }
    o[i++] = '\'';
    o[i] = 0;
    return 0;
}

/* run tail with L = windows matching pat */
static int sel(sd_bus *b, const char *pat, const char *tail)
{
    char q[1100], code[4096];
    if (strlen(pat) > 256 || jsq(q, sizeof q, pat)) return fprintf(stderr, "unwl: pattern too long\n"), -1;
    snprintf(code, sizeof code, WSEL "%s", q, tail);
    return jsrun(b, code);
}

static int windows(sd_bus *b, const char *pat)
{
    return sel(b, pat, "L.forEach(function(w){out((w===workspace.activeWindow?'* ':'  ')+w.pid+'\\t'+w.resourceClass+'\\t'+w.caption)})") != 0;
}

static int focus(sd_bus *b, const char *pat)
{
    capture = 1;
    cl = 0;
    *cb = 0;
    if (sel(b, pat, "if(L.length){L[0].minimized=false;workspace.activeWindow=L[0];out('ok')}else out('none')")) return 1;
    if (!strncmp(cb, "ok", 2)) return 0;
    if (!strncmp(cb, "none", 4)) fprintf(stderr, "unwl: no window matches '%s'\n", pat);
    else fprintf(stderr, "unwl: %s", cb);
    return 1;
}

static int waitw(sd_bus *b, const char *pat, double secs)
{
    double end = now() + secs;
    capture = 1;
    for (;;) {
        cl = 0;
        *cb = 0;
        if (sel(b, pat, "out(L.length)") < 0) return 1;
        if (atoi(cb) > 0) return 0;
        if (now() >= end) return fprintf(stderr, "unwl: timed out waiting for '%s'\n", pat), 1;
        usleep(200000);
    }
}

/* write KWin's raw pixels (4 bytes each, QImage format fmt) as an RGB PNG */
static int save(const char *file, unsigned char *p, uint32_t w, uint32_t h, uint32_t stride, uint32_t fmt)
{
    /* QImage: 4-6 are stored B G R A, 16-18 are stored R G B A */
    int bgr = fmt >= 4 && fmt <= 6;
    if (!bgr && !(fmt >= 16 && fmt <= 18)) return fprintf(stderr, "unwl: unsupported image format %u\n", fmt), 1;
    /* drop alpha in place; the output never overtakes the input */
    unsigned char *o = p;
    for (uint32_t y = 0; y < h; y++)
        for (unsigned char *q = p + (size_t)y * stride, *end = q + (size_t)w * 4; q < end; q += 4) {
            unsigned char c0 = q[0], c1 = q[1], c2 = q[2];
            *o++ = bgr ? c2 : c0;
            *o++ = c1;
            *o++ = bgr ? c0 : c2;
        }
    png_image img = {.version = PNG_IMAGE_VERSION, .width = w, .height = h, .format = PNG_FORMAT_RGB};
    if (!png_image_write_to_file(&img, file, 0, p, 0, NULL))
        return fprintf(stderr, "unwl: cannot write '%s': %s\n", file, img.message), 1;
    return 0;
}

/* whole desktop, or the rectangle r = X Y WIDTH HEIGHT, saved as PNG */
static int screenshot(sd_bus *b, const char *file, const int *r)
{
    static const char *path = "/org/kde/KWin/ScreenShot2", *iface = "org.kde.KWin.ScreenShot2";
    sd_bus_error e = SD_BUS_ERROR_NULL;
    sd_bus_message *m = NULL;
    uint32_t w = 0, h = 0, stride = 0, fmt = 0;
    const char *k;
    int fd[2], res, ret = 1;
    if (pipe(fd)) return fprintf(stderr, "unwl: %s\n", strerror(errno)), 1;
    res = r ? sd_bus_call_method(b, KW, path, iface, "CaptureArea", &e, &m, "iiuua{sv}h", r[0], r[1], (uint32_t)r[2], (uint32_t)r[3], 0, fd[1])
            : sd_bus_call_method(b, KW, path, iface, "CaptureWorkspace", &e, &m, "a{sv}h", 0, fd[1]);
    close(fd[1]);
    if (res < 0) {
        fprintf(stderr, "unwl: screenshot failed: %s\n", e.message ?: strerror(-res));
        if (sd_bus_error_has_name(&e, "org.kde.KWin.ScreenShot2.Error.NoAuthorized"))
            fprintf(stderr, "unwl: KWin only allows the installed program; run install.sh\n");
        goto out;
    }
    if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0) goto bad_reply;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        if (sd_bus_message_read(m, "s", &k) < 0) goto bad_reply;
        uint32_t *u = !strcmp(k, "width") ? &w : !strcmp(k, "height") ? &h : !strcmp(k, "stride") ? &stride : !strcmp(k, "format") ? &fmt : NULL;
        if (u ? sd_bus_message_read(m, "v", "u", u) < 0 : sd_bus_message_skip(m, "v") < 0) goto bad_reply;
        sd_bus_message_exit_container(m);
    }
    if (!w || !h || w > 32767 || h > 32767 || stride < w * 4 || stride > 1 << 18) goto bad_reply;
    size_t size = (size_t)stride * h, got = 0;
    unsigned char *p = malloc(size);
    if (!p) {
        fprintf(stderr, "unwl: out of memory\n");
        goto out;
    }
    struct pollfd in = {fd[0], POLLIN, 0};
    while (got < size && poll(&in, 1, 5000) > 0) {
        ssize_t n = read(fd[0], p + got, size - got);
        if (n <= 0) break;
        got += n;
    }
    if (got == size) ret = save(file, p, w, h, stride, fmt);
    else fprintf(stderr, "unwl: screenshot data was cut short\n");
    free(p);
    goto out;
bad_reply:
    fprintf(stderr, "unwl: unexpected reply from KWin\n");
out:
    close(fd[0]);
    sd_bus_message_unref(m);
    sd_bus_error_free(&e);
    return ret;
}

int main(int c, char **v)
{
    sd_bus *b;
    char *a = c > 1 ? v[1] : "";
    int x, y, i, p[4];
    if (!strcmp(a, "watch")) return watch();
    if (sd_bus_open_user(&b) < 0) return 1;
    if (!strcmp(a, "pos")) {
        if (!alive(b)) return 1;
        pos(&x, &y);
        return printf("%d %d\n", x, y), 0;
    }
    if (!strcmp(a, "status")) return status(b);
    if (!strcmp(a, "daemon")) return daemon_(b);
    if (!strcmp(a, "js") && c > 2) return jsrun(b, v[2]);
    if (!strcmp(a, "ev") && c > 2) return ev(b, v[2]) < 0;
    if (!strcmp(a, "move") && c > 3) {
        for (i = 0; i < 2; i++)
            if (num(v[2 + i], &p[i])) return bad("coordinate", v[2 + i]);
        return !alive(b) ? 1 : mv(b, p[0], p[1]);
    }
    if (!strcmp(a, "drag") && c > 5) {
        const char *n = btn(c > 6 ? v[6] : "l");
        for (i = 0; i < 4; i++)
            if (num(v[2 + i], &p[i])) return bad("coordinate", v[2 + i]);
        if (!n) return bad("button", v[6]);
        return !alive(b) ? 1 : drag(b, n, p);
    }
    if (!strcmp(a, "click")) return click(b, c > 2 ? v[2] : "l");
    if (!strcmp(a, "key") && c > 2) return key(b, v[2]);
    if ((!strcmp(a, "down") || !strcmp(a, "up")) && c > 2) return hold(b, v[2], *a == 'd');
    if (!strcmp(a, "type") && c > 2) return type(b, v[2]);
    if (!strcmp(a, "scroll") && c > 2) {
        if (num(v[2], &i)) return bad("step count", v[2]);
        if (c > 3 && strcmp(v[3], "h")) return bad("scroll direction", v[3]);
        return scroll(b, i, c > 3);
    }
    if (!strcmp(a, "screenshot") && (c == 3 || c == 7)) {
        for (i = 0; c == 7 && i < 4; i++)
            if (num(v[3 + i], &p[i]) || (i > 1 && p[i] <= 0)) return bad(i > 1 ? "size" : "coordinate", v[3 + i]);
        return screenshot(b, v[2], c == 7 ? p : NULL);
    }
    if (!strcmp(a, "windows")) return windows(b, c > 2 ? v[2] : "");
    if (!strcmp(a, "focus") && c > 2) return focus(b, v[2]);
    if (!strcmp(a, "wait") && c > 2) {
        char *end = "";
        double secs = c > 3 ? strtod(v[3], &end) : 10;
        if ((c > 3 && (end == v[3] || *end)) || !(secs >= 0)) return bad("timeout", v[3]);
        return waitw(b, v[2], secs);
    }
    fprintf(stderr,
        "unwl daemon | status | pos | watch\n"
        "     move X Y | drag X1 Y1 X2 Y2 [l|r|m] | click [l|r|m] | scroll N [h]   (N>0 up/right)\n"
        "     key a+b | down a+b | up a+b | type TEXT   (US layout)\n"
        "     screenshot FILE.png [X Y WIDTH HEIGHT]   (whole desktop without a region)\n"
        "     windows [PATTERN] | focus PATTERN | wait PATTERN [SECONDS]   (matches title or class)\n"
        "     ev 'NAME V ...' | js CODE\n");
    return 2;
}
