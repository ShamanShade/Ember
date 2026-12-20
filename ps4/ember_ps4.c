/* Ember Lite: the Ember chat server as a native PS4 homebrew app.
 *
 * It speaks the same line-JSON protocol as server.py and uses the same campfire.db, so the
 * desktop app connects to it unchanged and ps4_handover.py on the PC can move the database between
 * the PS4 and the PC. Text chat only: channels, DMs, history, typing, blocks, mutes, bans and
 * the word filter. Everything else answers "isn't available while Ember runs on the PS4".
 *
 * Also builds on Linux/macOS (make -f Makefile.host) so tests/test_ps4_server.py can check it.
 */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>
#include <signal.h>
#include <strings.h>

#if defined(MSG_NOSIGNAL) && !defined(EMBER_PS4)     /* PS4: musl's value isn't FreeBSD's; SIGPIPE is ignored anyway */
#define MSG_NOSIGNAL_FLAG MSG_NOSIGNAL
#else
#define MSG_NOSIGNAL_FLAG 0
#endif
static void signal_ignore_pipe(void) { signal(SIGPIPE, SIG_IGN); }

#include "cJSON.h"
#include "sqlite3.h"
#include "scrypt.h"

#define SERVER_VERSION "ps4-lite-5"
#define MAX_LINE (2 * 1024 * 1024)      /* same as server.py */
#define MAX_OUT (8 * 1024 * 1024)       /* a reader this far behind is dropped */
#define MAX_TEXT 2000
#define HISTORY 100
#define LOGIN_TIMEOUT 30.0
#define RATE 5.0
#define BURST 10.0
#define TYPING_EVERY 2.5
#define MAX_SESSIONS 128
#define SNAPSHOT_EVERY 20.0             /* the most chat the PC can miss if the PS4 just switches off */
#define HANDOVER_WAIT 90.0              /* seconds to wait for the PC to hand over the database */
#define NA "That isn't available while Ember runs on the PS4"

static const char *DEFAULT_RULES =
    "Ember rules - zero tolerance\n\n"
    "1. No harassment, bullying, threats or hate towards anyone.\n"
    "2. No sexual content, nudity or anything involving minors.\n"
    "3. No violent, gory or shocking content.\n"
    "4. No spam, scams or sharing other people's private information.\n"
    "5. No illegal content.\n\n"
    "Breaking these gets your messages removed and your account banned.\n"
    "Report anything that breaks them: right-click (or press and hold) a message or a person > Report.\n"
    "Block anyone you don't want to hear from: right-click them > Block.";

/* ------------------------------------------------------------------ platform */
#ifdef EMBER_PS4
#include <orbis/libkernel.h>

static void notify(const char *fmt, ...) {          /* a pop-up in the PS4's corner */
    OrbisNotificationRequest req;
    memset(&req, 0, sizeof req);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof req.message, fmt, ap);
    va_end(ap);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}
static const char *DATA_DIR = "/data/ember";
#else
static void notify(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
static const char *DATA_DIR = ".";
#endif

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static char *path(const char *name) {      /* not reentrant: one path at a time */
    static char buf[2][512];
    static int i;
    i ^= 1;
    snprintf(buf[i], sizeof buf[i], "%s/%s", DATA_DIR, name);
    return buf[i];
}

static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

static void trace(const char *fmt, ...) {
    /* startup steps in log.txt, written at once: after a crash it shows the last step that worked.
       The PC prints it (ps4_handover.py) when the PS4 doesn't start serving. */
    FILE *f = fopen(path("log.txt"), "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "%.0f ", now());
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

static void fail(const char *what) {
    /* stay open with the reason on screen: an app that just quits looks like a crash */
    trace("FAILED: %s", what);
    while (1) {
        notify("Ember can't start: %s", what);
#ifndef EMBER_PS4
        exit(1);
#endif
        sleep(30);
    }
}

static int random_bytes(uint8_t *out, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, out + got, n - got);
        if (r <= 0) { close(fd); return -1; }
        got += (size_t)r;
    }
    close(fd);
    return 0;
}

/* ------------------------------------------------------------------ text helpers */
static int utf8_valid(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i];
        size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!len || i + len > n || (len == 2 && c < 0xc2)) return 0;
        uint32_t cp = len == 1 ? c : len == 2 ? c & 0x1f : len == 3 ? c & 0x0f : c & 0x07;
        for (size_t k = 1; k < len; k++) {
            if ((s[i + k] & 0xc0) != 0x80) return 0;
            cp = cp << 6 | (s[i + k] & 0x3f);
        }
        if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10ffff)) || (cp >= 0xd800 && cp <= 0xdfff))
            return 0;
        i += len;
    }
    return 1;
}

static size_t utf8_chars(const char *s) {
    size_t n = 0;
    for (; *s; s++) n += ((unsigned char)*s & 0xc0) != 0x80;
    return n;
}

static int name_ok(const char *s) {        /* ^[A-Za-z0-9_\-]{3,20}$ */
    size_t n = strlen(s);
    if (n < 3 || n > 20) return 0;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-') return 0;
    return 1;
}

static const char *jstr(cJSON *msg, const char *key) {   /* a string field, or "" */
    cJSON *v = cJSON_GetObjectItemCaseSensitive(msg, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

/* ------------------------------------------------------------------ database */
static sqlite3 *db;
static char sqlite_said[256];        /* SQLite's last log line: names the system call that failed */


static sqlite3_stmt *q(const char *sql, const char *types, ...) {
    /* types: i = int64, d = double, s = text, b = blob (ptr, len) */
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        notify("Ember: database error %s", sqlite3_errmsg(db));
        return NULL;
    }
    va_list ap;
    va_start(ap, types);
    for (int i = 0; types[i]; i++) {
        switch (types[i]) {
        case 'i': sqlite3_bind_int64(st, i + 1, va_arg(ap, int64_t)); break;
        case 'd': sqlite3_bind_double(st, i + 1, va_arg(ap, double)); break;
        case 's': sqlite3_bind_text(st, i + 1, va_arg(ap, const char *), -1, SQLITE_TRANSIENT); break;
        case 'b': { const void *p = va_arg(ap, const void *); int n = va_arg(ap, int);
                    sqlite3_bind_blob(st, i + 1, p, n, SQLITE_TRANSIENT); break; }
        }
    }
    va_end(ap);
    return st;
}

static int exec_done(sqlite3_stmt *st) {
    int rc = st ? sqlite3_step(st) : SQLITE_ERROR;
    if (st) sqlite3_finalize(st);
    return rc == SQLITE_DONE || rc == SQLITE_ROW;
}

static char *setting(const char *key, const char *dflt) {   /* caller frees */
    sqlite3_stmt *st = q("SELECT value FROM settings WHERE key=?", "s", key);
    char *out = NULL;
    if (st && sqlite3_step(st) == SQLITE_ROW) out = strdup((const char *)sqlite3_column_text(st, 0));
    if (st) sqlite3_finalize(st);
    return out ? out : strdup(dflt);
}

static int64_t q_int(int64_t dflt, const char *sql, const char *types, ...) {
    /* only used with up to two integer arguments */
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return dflt;
    va_list ap;
    va_start(ap, types);
    for (int i = 0; types[i]; i++) {
        if (types[i] == 'i') sqlite3_bind_int64(st, i + 1, va_arg(ap, int64_t));
        else sqlite3_bind_text(st, i + 1, va_arg(ap, const char *), -1, SQLITE_TRANSIENT);
    }
    va_end(ap);
    int64_t v = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : dflt;
    sqlite3_finalize(st);
    return v;
}

static char *user_name(int64_t uid) {      /* caller frees */
    sqlite3_stmt *st = q("SELECT name FROM users WHERE id=?", "i", uid);
    char *out = NULL;
    if (st && sqlite3_step(st) == SQLITE_ROW) out = strdup((const char *)sqlite3_column_text(st, 0));
    if (st) sqlite3_finalize(st);
    return out ? out : strdup("?");
}

static int64_t user_id(const char *name) {
    return q_int(0, "SELECT id FROM users WHERE name=?", "s", name);   /* name is COLLATE NOCASE */
}

static int blocked(int64_t who, int64_t whom) {
    return q_int(0, "SELECT 1 FROM blocks WHERE uid=? AND blocked=?", "ii", who, whom) == 1;
}

static int is_private(const char *room) {
    return q_int(0, "SELECT 1 FROM room_roles WHERE room=? LIMIT 1", "s", room) == 1;
}

static int room_ok(const char *room) {     /* private channels stay on the PC server */
    return q_int(0, "SELECT 1 FROM rooms WHERE name=?", "s", room) == 1 && !is_private(room);
}

/* ------------------------------------------------------------------ sessions */
typedef struct {
    int fd;
    int64_t uid;                       /* 0 until logged in */
    char name[32], ip[64];
    char *in; size_t inlen, incap;
    char *out; size_t outlen, outcap;
    double tokens, last, busy_until, login_deadline, typed_at;
    int closing;                       /* close once the output is sent */
    int dead;
} Session;

static Session *sessions[MAX_SESSIONS];
static int dirty;                      /* the database changed since the last snapshot */

static void send_raw(Session *s, const char *data, size_t n) {
    if (s->dead) return;
    if (s->outlen + n > MAX_OUT) { s->dead = 1; return; }
    if (s->outlen + n > s->outcap) {
        size_t cap = s->outcap ? s->outcap : 4096;
        while (cap < s->outlen + n) cap *= 2;
        s->out = realloc(s->out, cap);
        s->outcap = cap;
    }
    memcpy(s->out + s->outlen, data, n);
    s->outlen += n;
}

static void send_obj(Session *s, cJSON *obj) {      /* does not free obj */
    char *txt = cJSON_PrintUnformatted(obj);
    if (!txt) return;
    send_raw(s, txt, strlen(txt));
    send_raw(s, "\n", 1);
    free(txt);
}

static void send_free(Session *s, cJSON *obj) { send_obj(s, obj); cJSON_Delete(obj); }

static cJSON *typed(const char *t) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "t", t);
    return o;
}

static void send_error(Session *s, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    cJSON *o = typed("error");
    cJSON_AddStringToObject(o, "msg", buf);
    send_free(s, o);
}

static Session *online(int64_t uid) {
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i] && !sessions[i]->dead && sessions[i]->uid == uid) return sessions[i];
    return NULL;
}

static void broadcast(cJSON *obj, Session *except) {
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i] && sessions[i]->uid && sessions[i] != except) send_obj(sessions[i], obj);
}

static int allow(Session *s) {              /* token bucket, like Session.allow() */
    double t = now();
    s->tokens = s->tokens + (t - s->last) * RATE;
    if (s->tokens > BURST) s->tokens = BURST;
    s->last = t;
    if (s->tokens >= 1) { s->tokens -= 1; return 1; }
    return 0;
}

/* ------------------------------------------------------------------ payloads */
static cJSON *user_entry(int64_t uid) {
    sqlite3_stmt *st = q("SELECT name, avhash, is_admin, color, status, deco FROM users WHERE id=?", "i", uid);
    cJSON *o = cJSON_CreateObject();
    if (st && sqlite3_step(st) == SQLITE_ROW) {
        cJSON_AddStringToObject(o, "name", (const char *)sqlite3_column_text(st, 0));
        cJSON_AddStringToObject(o, "avatar", "");
        cJSON_AddStringToObject(o, "av", (const char *)sqlite3_column_text(st, 1));
        cJSON_AddBoolToObject(o, "admin", sqlite3_column_int(st, 2));
        cJSON_AddStringToObject(o, "color", (const char *)sqlite3_column_text(st, 3));
        cJSON_AddStringToObject(o, "status", (const char *)sqlite3_column_text(st, 4));
        cJSON_AddStringToObject(o, "activity", "");
        cJSON_AddNumberToObject(o, "activity_since", 0);
        cJSON_AddStringToObject(o, "deco", (const char *)sqlite3_column_text(st, 5));
    }
    if (st) sqlite3_finalize(st);
    cJSON *roles = cJSON_AddArrayToObject(o, "roles");
    st = q("SELECT rid FROM user_roles WHERE uid=? ORDER BY rid", "i", uid);
    while (st && sqlite3_step(st) == SQLITE_ROW) cJSON_AddItemToArray(roles, cJSON_CreateNumber(sqlite3_column_int64(st, 0)));
    if (st) sqlite3_finalize(st);
    return o;
}

static cJSON *name_map(const char *sql) {   /* {"name": value} */
    cJSON *o = cJSON_CreateObject();
    sqlite3_stmt *st = q(sql, "");
    while (st && sqlite3_step(st) == SQLITE_ROW)
        cJSON_AddStringToObject(o, (const char *)sqlite3_column_text(st, 0), (const char *)sqlite3_column_text(st, 1));
    if (st) sqlite3_finalize(st);
    return o;
}

static cJSON *message_list(const char *conv, int64_t viewer) {
    /* the newest HISTORY messages, oldest first, without people the viewer blocked */
    cJSON *arr = cJSON_CreateArray();
    sqlite3_stmt *st = q(
        "SELECT * FROM (SELECT m.id, u.name, u.is_admin, m.text, m.ts, m.edited, m.uid, m.file_id, f.name, f.size"
        " FROM messages m JOIN users u ON u.id=m.uid LEFT JOIN files f ON f.id=m.file_id"
        " WHERE m.conv=? ORDER BY m.id DESC LIMIT ?) ORDER BY id", "si", conv, (int64_t)HISTORY);
    while (st && sqlite3_step(st) == SQLITE_ROW) {
        if (viewer && blocked(viewer, sqlite3_column_int64(st, 6))) continue;
        cJSON *m = cJSON_CreateObject();
        cJSON_AddNumberToObject(m, "id", (double)sqlite3_column_int64(st, 0));
        cJSON_AddStringToObject(m, "user", (const char *)sqlite3_column_text(st, 1));
        cJSON_AddBoolToObject(m, "admin", sqlite3_column_int(st, 2));
        cJSON_AddStringToObject(m, "text", (const char *)sqlite3_column_text(st, 3));
        cJSON_AddNumberToObject(m, "ts", sqlite3_column_double(st, 4));
        if (sqlite3_column_type(st, 5) != SQLITE_NULL && sqlite3_column_double(st, 5))
            cJSON_AddNumberToObject(m, "edited", sqlite3_column_double(st, 5));
        if (sqlite3_column_type(st, 7) != SQLITE_NULL) {      /* files sent while on the PC */
            cJSON *f = cJSON_AddObjectToObject(m, "file");
            cJSON_AddNumberToObject(f, "id", (double)sqlite3_column_int64(st, 7));
            if (sqlite3_column_type(st, 8) == SQLITE_NULL) cJSON_AddBoolToObject(f, "deleted", 1);
            else {
                cJSON_AddStringToObject(f, "name", (const char *)sqlite3_column_text(st, 8));
                cJSON_AddNumberToObject(f, "size", (double)sqlite3_column_int64(st, 9));
            }
        }
        cJSON_AddItemToArray(arr, m);
    }
    if (st) sqlite3_finalize(st);
    return arr;
}

static void dm_key(char *buf, size_t n, int64_t a, int64_t b) {
    snprintf(buf, n, "dm:%lld:%lld", (long long)(a < b ? a : b), (long long)(a < b ? b : a));
}

/* ------------------------------------------------------------------ word filter */
static int word_char(unsigned char c) { return isalnum(c) || c == '_' || c >= 0x80; }

static char *filter_text(Session *s, const char *text) {
    /* mask (or refuse) the admins' listed words, like Server.filter_text. Returns a new string or NULL. */
    char *raw = setting("filter_words", ""), *mode = setting("filter_mode", "mask");
    char *out = strdup(text);
    int hit = 0;
    for (char *w = strtok(raw, ",\n"); w; w = strtok(NULL, ",\n")) {
        while (isspace((unsigned char)*w)) w++;
        size_t wl = strlen(w);
        while (wl && isspace((unsigned char)w[wl - 1])) w[--wl] = 0;
        if (!wl) continue;
        size_t tl = strlen(out);
        for (size_t i = 0; i + wl <= tl; i++) {
            if (strncasecmp(out + i, w, wl)) continue;
            if (i && word_char((unsigned char)out[i - 1])) continue;
            if (i + wl < tl && word_char((unsigned char)out[i + wl])) continue;
            hit = 1;
            memset(out + i + 1, '*', wl - 1);          /* shortcut: ASCII words only, like most filters */
            i += wl - 1;
        }
    }
    int block = hit && !strcmp(mode, "block");
    free(raw); free(mode);
    if (block) {
        free(out);
        send_error(s, "That message has a word that isn't allowed here");
        return NULL;
    }
    return out;
}

static char *clean_text(Session *s, cJSON *msg) {   /* NULL: nothing to send */
    const char *src = jstr(msg, "text");
    char *t = malloc(strlen(src) + 1), *d = t;
    for (const char *p = src; *p; p++) if (*p != '\r') *d++ = *p;
    *d = 0;
    char *start = t;
    while (isspace((unsigned char)*start)) start++;
    size_t n = strlen(start);
    while (n && isspace((unsigned char)start[n - 1])) start[--n] = 0;
    char *res = NULL;
    if (!n) ;
    else if (utf8_chars(start) > MAX_TEXT) send_error(s, "Message too long (max %d characters)", MAX_TEXT);
    else res = filter_text(s, start);
    free(t);
    return res;
}

static int muted(Session *s) {
    sqlite3_stmt *st = q("SELECT muted_until, mute_reason FROM users WHERE id=?", "i", s->uid);
    int out = 0;
    if (st && sqlite3_step(st) == SQLITE_ROW) {
        double left = sqlite3_column_double(st, 0) - now();
        const char *reason = (const char *)sqlite3_column_text(st, 1);
        if (left > 0) {
            char when[64];
            if (left > 10.0 * 365 * 86400) snprintf(when, sizeof when, "until an admin unmutes you");
            else { int mins = (int)(left / 60) + 1; snprintf(when, sizeof when, "for %d more minute%s", mins, mins != 1 ? "s" : ""); }
            if (*reason) send_error(s, "You are muted %s (%s)", when, reason);
            else send_error(s, "You are muted %s", when);
            out = 1;
        }
    }
    if (st) sqlite3_finalize(st);
    return out;
}

static int64_t add_message(const char *conv, int64_t uid, const char *text, double ts) {
    if (!exec_done(q("INSERT INTO messages(conv, uid, text, ts) VALUES (?,?,?,?)", "sisd", conv, uid, text, ts))) return 0;
    dirty = 1;
    return sqlite3_last_insert_rowid(db);
}

/* ------------------------------------------------------------------ handlers */
static void on_history(Session *s, cJSON *msg) {
    const char *room = jstr(msg, "room");
    if (!room_ok(room)) { send_error(s, "No room %s", room); return; }
    cJSON *o = typed("history");
    cJSON_AddStringToObject(o, "room", room);
    cJSON_AddItemToObject(o, "messages", message_list(room, s->uid));
    send_free(s, o);
}

static void on_msg(Session *s, cJSON *msg) {
    const char *room = jstr(msg, "room");
    char *text = clean_text(s, msg);
    if (!text) return;
    if (!room_ok(room)) { send_error(s, "No room %s", room); free(text); return; }
    double ts = now();
    int64_t mid = add_message(room, s->uid, text, ts);
    if (mid) {
        cJSON *o = typed("msg");
        cJSON_AddStringToObject(o, "room", room);
        cJSON_AddNumberToObject(o, "id", (double)mid);
        cJSON_AddStringToObject(o, "user", s->name);
        cJSON_AddStringToObject(o, "text", text);
        cJSON_AddNumberToObject(o, "ts", ts);
        cJSON_AddBoolToObject(o, "admin", q_int(0, "SELECT is_admin FROM users WHERE id=?", "i", s->uid));
        for (int i = 0; i < MAX_SESSIONS; i++)
            if (sessions[i] && sessions[i]->uid && !blocked(sessions[i]->uid, s->uid)) send_obj(sessions[i], o);
        cJSON_Delete(o);
    }
    free(text);
}

static int dm_blocked(Session *s, int64_t tid) {
    if (blocked(s->uid, tid)) { send_error(s, "You blocked them - unblock them first (right-click > Unblock)"); return 1; }
    if (blocked(tid, s->uid)) { send_error(s, "You can't message them"); return 1; }
    return 0;
}

static void on_dm(Session *s, cJSON *msg) {
    char *text = clean_text(s, msg);
    if (!text) return;
    int64_t tid = user_id(jstr(msg, "to"));
    if (!tid) { send_error(s, "No such user"); free(text); return; }
    if (dm_blocked(s, tid)) { free(text); return; }
    char conv[64];
    dm_key(conv, sizeof conv, s->uid, tid);
    double ts = now();
    int64_t mid = add_message(conv, s->uid, text, ts);
    if (mid) {
        char *to = user_name(tid);
        cJSON *o = typed("dm");
        cJSON_AddStringToObject(o, "from", s->name);
        cJSON_AddStringToObject(o, "to", to);
        cJSON_AddNumberToObject(o, "id", (double)mid);
        cJSON_AddStringToObject(o, "text", text);
        cJSON_AddNumberToObject(o, "ts", ts);
        cJSON_AddBoolToObject(o, "admin", q_int(0, "SELECT is_admin FROM users WHERE id=?", "i", s->uid));
        send_obj(s, o);
        Session *t = tid != s->uid ? online(tid) : NULL;
        if (t) send_obj(t, o);
        cJSON_Delete(o);
        free(to);
    }
    free(text);
}

static void on_dm_history(Session *s, cJSON *msg) {
    int64_t tid = user_id(jstr(msg, "with"));
    if (!tid) { send_error(s, "No such user"); return; }
    char conv[64], *name = user_name(tid);
    dm_key(conv, sizeof conv, s->uid, tid);
    cJSON *o = typed("dm_history");
    cJSON_AddStringToObject(o, "with", name);
    cJSON_AddItemToObject(o, "messages", message_list(conv, 0));
    send_free(s, o);
    free(name);
}

static void on_typing(Session *s, cJSON *msg) {
    double t = now();
    if (t - s->typed_at < TYPING_EVERY) return;
    s->typed_at = t;
    const char *conv = jstr(msg, "conv");
    cJSON *o = typed("typing");
    cJSON_AddStringToObject(o, "user", s->name);
    if (conv[0] == '#' && room_ok(conv)) {
        cJSON_AddStringToObject(o, "conv", conv);
        for (int i = 0; i < MAX_SESSIONS; i++)
            if (sessions[i] && sessions[i]->uid && sessions[i] != s) send_obj(sessions[i], o);
    } else if (conv[0] == '@') {
        int64_t tid = user_id(conv + 1);
        Session *t2 = tid && tid != s->uid ? online(tid) : NULL;
        if (t2) {
            char me[40];
            snprintf(me, sizeof me, "@%s", s->name);
            cJSON_AddStringToObject(o, "conv", me);
            send_obj(t2, o);
        }
    }
    cJSON_Delete(o);
}

/* sent by the app on its own: ignore quietly instead of printing an error in the chat */
static const char *QUIET[] = {"activity", "get_avatar", "get_banner", "get_profile", "voice_status", "voice_data",
                              "video_data", "video_watch", "video_unwatch", "voice_leave", NULL};

static void dispatch(Session *s, cJSON *msg) {
    const char *t = jstr(msg, "t");
    if (!strcmp(t, "ping")) { send_free(s, typed("pong")); return; }
    if (!strcmp(t, "msg") || !strcmp(t, "dm")) {
        if (!allow(s)) { send_error(s, "Slow down - you're sending messages too fast"); return; }
        if (muted(s)) return;
        if (t[0] == 'm') on_msg(s, msg); else on_dm(s, msg);
        return;
    }
    if (!strcmp(t, "history")) { on_history(s, msg); return; }
    if (!strcmp(t, "dm_history")) { on_dm_history(s, msg); return; }
    if (!strcmp(t, "typing")) { on_typing(s, msg); return; }
    for (int i = 0; QUIET[i]; i++) if (!strcmp(t, QUIET[i])) return;
    send_error(s, NA);
}

/* ------------------------------------------------------------------ login */
static cJSON *hello(void) {
    char *rules = setting("rules", ""), *contact = setting("contact", "");
    cJSON *o = typed("hello");
    cJSON_AddNumberToObject(o, "version", 2);
    cJSON_AddStringToObject(o, "server", SERVER_VERSION);
    cJSON *f = cJSON_AddArrayToObject(o, "features");
    cJSON_AddItemToArray(f, cJSON_CreateString("typing"));
    cJSON_AddStringToObject(o, "rules", *rules ? rules : DEFAULT_RULES);
    cJSON_AddStringToObject(o, "contact", contact);
    free(rules); free(contact);
    return o;
}

static void login_fail(Session *s, const char *reason, const char *flag) {
    cJSON *o = typed("login_fail");
    cJSON_AddStringToObject(o, "reason", reason);
    if (flag) cJSON_AddBoolToObject(o, flag, 1);
    if (flag && !strcmp(flag, "need_rules")) {
        char *rules = setting("rules", "");
        cJSON_AddStringToObject(o, "rules", *rules ? rules : DEFAULT_RULES);
        free(rules);
    }
    send_free(s, o);
}

static void kick(Session *s, const char *reason) {
    cJSON *o = typed("kicked");
    cJSON_AddStringToObject(o, "reason", reason);
    send_free(s, o);
    s->closing = 1;
}

static void finish_login(Session *s, int64_t uid, int registered) {
    Session *old = online(uid);
    if (old && old != s) {
        kick(old, "Logged in from another location");
        old->uid = 0;                          /* no "left" message: they're still here */
    }
    exec_done(q("UPDATE users SET last_ip=? WHERE id=?", "si", s->ip, uid));
    dirty = 1;
    char *name = user_name(uid);
    snprintf(s->name, sizeof s->name, "%s", name);
    free(name);
    s->uid = uid;

    cJSON *o = typed("login_ok");
    cJSON_AddStringToObject(o, "user", s->name);
    cJSON_AddBoolToObject(o, "admin", q_int(0, "SELECT is_admin FROM users WHERE id=?", "i", uid));
    cJSON_AddBoolToObject(o, "registered", registered);
    cJSON *rooms = cJSON_AddArrayToObject(o, "rooms");
    sqlite3_stmt *st = q("SELECT name FROM rooms WHERE name NOT IN (SELECT room FROM room_roles) ORDER BY rowid", "");
    while (st && sqlite3_step(st) == SQLITE_ROW) cJSON_AddItemToArray(rooms, cJSON_CreateString((const char *)sqlite3_column_text(st, 0)));
    if (st) sqlite3_finalize(st);
    cJSON_AddObjectToObject(o, "private_rooms");
    cJSON *users = cJSON_AddArrayToObject(o, "users");
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i] && sessions[i]->uid) cJSON_AddItemToArray(users, user_entry(sessions[i]->uid));
    cJSON_AddArrayToObject(o, "roles");
    cJSON_AddObjectToObject(o, "user_roles");
    cJSON_AddArrayToObject(o, "perms");
    char *mode = setting("signup", "approval");
    cJSON_AddStringToObject(o, "signup", mode);
    free(mode);
    cJSON_AddArrayToObject(o, "pending");
    cJSON *bl = cJSON_AddArrayToObject(o, "blocked");
    st = q("SELECT u.name FROM blocks b JOIN users u ON u.id=b.blocked WHERE b.uid=? ORDER BY u.name COLLATE NOCASE", "i", uid);
    while (st && sqlite3_step(st) == SQLITE_ROW) cJSON_AddItemToArray(bl, cJSON_CreateString((const char *)sqlite3_column_text(st, 0)));
    if (st) sqlite3_finalize(st);
    cJSON_AddNumberToObject(o, "reports", 0);
    cJSON_AddItemToObject(o, "colors", name_map("SELECT name, color FROM users WHERE color != ''"));
    cJSON_AddItemToObject(o, "avatars", name_map("SELECT name, avhash FROM users WHERE avhash != ''"));
    cJSON_AddItemToObject(o, "decos", name_map("SELECT name, deco FROM users WHERE deco != ''"));
    cJSON *dms = cJSON_AddArrayToObject(o, "dms");
    char like1[40], like2[40];
    snprintf(like1, sizeof like1, "dm:%lld:%%", (long long)uid);
    snprintf(like2, sizeof like2, "dm:%%:%lld", (long long)uid);
    st = q("SELECT conv FROM messages WHERE conv LIKE ? OR conv LIKE ? GROUP BY conv ORDER BY MAX(id) DESC LIMIT 50", "ss", like1, like2);
    while (st && sqlite3_step(st) == SQLITE_ROW) {
        long long a = 0, b = 0;
        if (sscanf((const char *)sqlite3_column_text(st, 0), "dm:%lld:%lld", &a, &b) != 2) continue;
        int64_t other = a == uid ? b : a;
        if (q_int(0, "SELECT 1 FROM users WHERE id=?", "i", other) != 1) continue;
        char *n = user_name(other);
        cJSON_AddItemToArray(dms, cJSON_CreateString(n));
        free(n);
    }
    if (st) sqlite3_finalize(st);
    cJSON_AddStringToObject(o, "server", SERVER_VERSION);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(o, "features"), cJSON_CreateString("typing"));
    send_free(s, o);

    /* friends list (read-only here), and empty groups/voice so the app has nothing stale */
    cJSON *fr = typed("friends");
    cJSON *flist = cJSON_AddArrayToObject(fr, "friends");
    st = q("SELECT u.id, u.name FROM friends f JOIN users u ON u.id=f.b WHERE f.a=? ORDER BY u.name COLLATE NOCASE", "i", uid);
    while (st && sqlite3_step(st) == SQLITE_ROW) {
        cJSON *f = cJSON_CreateObject();
        cJSON_AddStringToObject(f, "name", (const char *)sqlite3_column_text(st, 1));
        cJSON_AddBoolToObject(f, "online", online(sqlite3_column_int64(st, 0)) != NULL);
        cJSON_AddItemToArray(flist, f);
    }
    if (st) sqlite3_finalize(st);
    cJSON *req = cJSON_AddArrayToObject(fr, "requests");
    st = q("SELECT u.name FROM friend_requests r JOIN users u ON u.id=r.src WHERE r.dst=? ORDER BY u.name", "i", uid);
    while (st && sqlite3_step(st) == SQLITE_ROW) cJSON_AddItemToArray(req, cJSON_CreateString((const char *)sqlite3_column_text(st, 0)));
    if (st) sqlite3_finalize(st);
    send_free(s, fr);
    cJSON *g = typed("groups"); cJSON_AddArrayToObject(g, "groups"); send_free(s, g);
    cJSON *v = typed("voice_state"); cJSON_AddArrayToObject(v, "channels"); send_free(s, v);
    char *rules = setting("rules", ""), *contact = setting("contact", ""), *giphy = setting("giphy_key", "");
    cJSON *c = typed("config");
    cJSON_AddStringToObject(c, "giphy_key", giphy);
    cJSON_AddStringToObject(c, "web_url", "");
    cJSON_AddStringToObject(c, "https_domain", "");
    cJSON_AddStringToObject(c, "rules", *rules ? rules : DEFAULT_RULES);
    cJSON_AddStringToObject(c, "contact", contact);
    send_free(s, c);
    free(rules); free(contact); free(giphy);
    st = q("SELECT muted_until, mute_reason FROM users WHERE id=?", "i", uid);
    if (st && sqlite3_step(st) == SQLITE_ROW && sqlite3_column_double(st, 0) > now()) {
        cJSON *m = typed("muted");
        cJSON_AddNumberToObject(m, "until", sqlite3_column_double(st, 0));
        cJSON_AddStringToObject(m, "reason", (const char *)sqlite3_column_text(st, 1));
        send_free(s, m);
    }
    if (st) sqlite3_finalize(st);

    cJSON *join = user_entry(uid);
    cJSON_AddStringToObject(join, "t", "user_join");
    broadcast(join, s);
    cJSON_Delete(join);
    notify("Ember: %s joined", s->name);
}

static void on_login(Session *s, cJSON *msg) {
    if (strcmp(jstr(msg, "t"), "login")) return;
    char name[64];
    const char *raw = jstr(msg, "user"), *pw = jstr(msg, "pass");
    while (isspace((unsigned char)*raw)) raw++;
    snprintf(name, sizeof name, "%s", raw);
    for (size_t n = strlen(name); n && isspace((unsigned char)name[n - 1]); ) name[--n] = 0;
    if (!name_ok(name)) { login_fail(s, "Username must be 3-20 letters, numbers, _ or -", NULL); return; }
    if (utf8_chars(pw) < 4) { login_fail(s, "Password must be at least 4 characters", NULL); return; }
    if (cJSON_IsTrue(cJSON_GetObjectItem(msg, "transfer"))) {
        login_fail(s, "File transfers aren't available while Ember runs on the PS4", NULL);
        return;
    }
    uint8_t hash[32];
    sqlite3_stmt *st = q("SELECT id, salt, pwhash, pending, deleted, banned, ban_reason FROM users WHERE name=?", "s", name);
    if (!st) { login_fail(s, "Server error, try again", NULL); return; }
    if (sqlite3_step(st) != SQLITE_ROW) {
        sqlite3_finalize(st);
        if (!cJSON_IsTrue(cJSON_GetObjectItem(msg, "accept_rules"))) {
            login_fail(s, "New here? Read and agree to the rules to make your account", "need_rules");
            return;
        }
        char *mode = setting("signup", "approval");
        int open_signup = !strcmp(mode, "open");
        free(mode);
        if (!open_signup) {    /* approvals and invite codes are handled on the PC */
            login_fail(s, "New accounts can't be made while Ember runs on the PS4 - try again later", NULL);
            return;
        }
        uint8_t salt[16];
        if (random_bytes(salt, sizeof salt) || scrypt_hash((const uint8_t *)pw, strlen(pw), salt, 16, 1 << 14, 8, hash, 32)) {
            login_fail(s, "Server error, try again", NULL);
            return;
        }
        if (!exec_done(q("INSERT INTO users(name, salt, pwhash, created) VALUES (?,?,?,?)", "sbbd",
                         name, salt, 16, hash, 32, now()))) {
            login_fail(s, "Try again", NULL);
            return;
        }
        dirty = 1;
        notify("Ember: new account %s", name);
        finish_login(s, sqlite3_last_insert_rowid(db), 1);
        return;
    }
    int64_t uid = sqlite3_column_int64(st, 0);
    const void *salt = sqlite3_column_blob(st, 1);
    int slen = sqlite3_column_bytes(st, 1);
    const uint8_t *want = sqlite3_column_blob(st, 2);
    int wlen = sqlite3_column_bytes(st, 2);
    int pending = sqlite3_column_int(st, 3), deleted = sqlite3_column_int(st, 4), banned = sqlite3_column_int(st, 5);
    char reason[256];
    snprintf(reason, sizeof reason, "%s", (const char *)sqlite3_column_text(st, 6));
    int ok = scrypt_hash((const uint8_t *)pw, strlen(pw), salt, (size_t)slen, 1 << 14, 8, hash, 32) == 0 && wlen == 32;
    unsigned diff = 0;
    for (int i = 0; ok && i < 32; i++) diff |= hash[i] ^ want[i];     /* constant time */
    sqlite3_finalize(st);
    if (!ok || diff) {
        s->busy_until = now() + 1;                                      /* slow down guessing */
        login_fail(s, "Wrong password for that username", NULL);
        return;
    }
    if (pending) { login_fail(s, "Your account is still waiting for an admin to approve it", "pending"); return; }
    if (deleted) { login_fail(s, "That account was deleted", NULL); return; }
    if (banned) {
        char buf[300];
        snprintf(buf, sizeof buf, "This account is banned%s%s", *reason ? ": " : "", reason);
        login_fail(s, buf, NULL);
        return;
    }
    finish_login(s, uid, 0);
}

/* ------------------------------------------------------------------ connections */
static void drop(int i) {
    Session *s = sessions[i];
    int64_t uid = s->uid;
    close(s->fd);
    sessions[i] = NULL;
    if (uid) {
        cJSON *o = typed("user_leave");
        cJSON_AddStringToObject(o, "name", s->name);
        broadcast(o, NULL);
        cJSON_Delete(o);
    }
    free(s->in); free(s->out); free(s);
}

static void handle_line(Session *s, char *line, size_t len) {
    if (!utf8_valid((unsigned char *)line, len)) { send_error(s, "Malformed message"); return; }
    cJSON *msg = cJSON_ParseWithLength(line, len);
    if (!cJSON_IsObject(msg)) { send_error(s, "Malformed message"); cJSON_Delete(msg); return; }
    if (s->uid) dispatch(s, msg); else on_login(s, msg);
    cJSON_Delete(msg);
}

static void process_input(Session *s) {
    size_t start = 0;
    if (!s->inlen) return;
    while (!s->dead && !s->closing && now() >= s->busy_until) {
        char *nl = memchr(s->in + start, '\n', s->inlen - start);
        if (!nl) break;
        size_t len = (size_t)(nl - (s->in + start));
        handle_line(s, s->in + start, len);
        start += len + 1;
    }
    memmove(s->in, s->in + start, s->inlen - start);
    s->inlen -= start;
    if (s->inlen > MAX_LINE) s->dead = 1;          /* a line longer than the limit */
}

static void accept_one(int lfd) {
    struct sockaddr_storage a;
    socklen_t al = sizeof a;
    int fd = accept(lfd, (struct sockaddr *)&a, &al);
    if (fd < 0) return;
    int slot = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) if (!sessions[i]) { slot = i; break; }
    if (slot < 0) { close(fd); return; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    Session *s = calloc(1, sizeof *s);
    s->fd = fd;
    s->tokens = BURST;
    s->last = now();
    s->login_deadline = now() + LOGIN_TIMEOUT;
    if (a.ss_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)&a)->sin_addr, s->ip, sizeof s->ip);
    sessions[slot] = s;
    sqlite3_stmt *st = q("SELECT reason FROM ip_bans WHERE ip=?", "s", s->ip);
    if (st && sqlite3_step(st) == SQLITE_ROW) {
        const char *r = (const char *)sqlite3_column_text(st, 0);
        char buf[300];
        snprintf(buf, sizeof buf, "This address is banned%s%s", *r ? ": " : "", r);
        kick(s, buf);
    } else send_free(s, hello());
    if (st) sqlite3_finalize(st);
}

/* ------------------------------------------------------------------ database handover */
static void snapshot(void) {
    /* a consistent copy the PC can download any time (ps4_handover.py) */
    unlink(path("snapshot.tmp"));
    char sql[600];
    snprintf(sql, sizeof sql, "VACUUM INTO '%s'", path("snapshot.tmp"));
    if (sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK && rename(path("snapshot.tmp"), path("snapshot.db")) == 0)
        dirty = 0;
    else notify("Ember: couldn't save a snapshot (%s: %s)", sqlite3_errmsg(db), sqlite_said);
}

static void wait_for_handover(void) {
    /* The PC sees "waiting", stops its server, uploads campfire.db.incoming, then "go". */
    FILE *f = fopen(path("waiting"), "w");
    if (f) { fprintf(f, "%.0f\n", now()); fclose(f); }
    notify("Ember: waiting for the PC to hand over the chat...");
    double until = now() + HANDOVER_WAIT;
    while (1) {
        if (exists(path("go"))) {
            trace("handover: got go");
            if (exists(path("campfire.db.incoming"))) {
                unlink(path("campfire.db-journal")); unlink(path("campfire.db-wal")); unlink(path("campfire.db-shm"));
                trace("handover: rename %s", rename(path("campfire.db.incoming"), path("campfire.db")) ? strerror(errno) : "ok");
            }
            unlink(path("go"));
            break;
        }
        if (now() > until && exists(path("campfire.db"))) {      /* PC is off: keep our own copy */
            unlink(path("campfire.db.incoming"));                    /* a handover that came too late */
            break;
        }
        if (now() > until) { notify("Ember: no chat data yet - turn on Host on my PS4 in Ember Server on your PC"); until = now() + 600; }
        sleep(1);
    }
    unlink(path("waiting"));
}

static void sqlite_log(void *unused, int code, const char *msg) {
    (void)unused;
    snprintf(sqlite_said, sizeof sqlite_said, "%s", msg);
    trace("sqlite %d: %s", code, msg);
}

/* The PS4 leaves out some system calls ("error 78": not implemented). SQLite lets an app swap the
   ones it uses: these try the real call and fill in from calls the PS4 does have. */
static int lstat_via_stat(const char *p, struct stat *st) { return stat(p, st); }   /* only follows symlinks */

static int fstat_safe(int fd, struct stat *st) {
    if (fstat(fd, st) == 0) return 0;
    if (errno != ENOSYS) return -1;
    off_t here = lseek(fd, 0, SEEK_CUR), end = lseek(fd, 0, SEEK_END);   /* SQLite needs the size */
    if (here < 0 || end < 0) return -1;
    lseek(fd, here, SEEK_SET);
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFREG | 0644;
    st->st_nlink = 1;
    st->st_size = end;
    st->st_blksize = 4096;
    return 0;
}

static int access_safe(const char *p, int mode) {
    if (access(p, mode) == 0) return 0;
    if (errno != ENOSYS) return -1;
    struct stat st;
    return stat(p, &st);              /* SQLite only asks whether a file exists or can be written */
}

static int fsync_works(void) {
    int fd = open(path("fsync.probe"), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) return 0;
    int ok = write(fd, "x", 1) == 1 && fsync(fd) == 0;
    close(fd);
    unlink(path("fsync.probe"));
    return ok;
}

static void open_db(void) {
    static char why[400];
    sqlite3_config(SQLITE_CONFIG_LOG, sqlite_log, NULL);       /* must come before SQLite starts */
    /* the PS4 has no lstat() (error 78, "not implemented"): SQLite only uses it to follow symlinks */
    sqlite3_vfs *vfs = sqlite3_vfs_find("unix-none");
    if (vfs && vfs->xSetSystemCall) {
        vfs->xSetSystemCall(vfs, "lstat", (sqlite3_syscall_ptr)lstat_via_stat);
        vfs->xSetSystemCall(vfs, "fstat", (sqlite3_syscall_ptr)fstat_safe);
        vfs->xSetSystemCall(vfs, "access", (sqlite3_syscall_ptr)access_safe);
    }
    /* without a working fsync SQLite can't finish any write: then skip syncing (the PC's 20-second
       copies are the safety net) */
    const char *sync = fsync_works() ? "FULL" : "OFF";
    trace("db: synchronous=%s", sync);
    trace("db: open");
    /* unix-none: no file locks (only this app uses the file, and PS4 locking is unreliable).
       The PC sends it in rollback-journal mode: this build has no WAL support. */
    if (sqlite3_open_v2(path("campfire.db"), &db, SQLITE_OPEN_READWRITE, "unix-none") != SQLITE_OK) {
        snprintf(why, sizeof why, "can't open the chat database (%s, error %d: %s)", sqlite3_errmsg(db),
                 sqlite3_system_errno(db), sqlite_said);
        fail(why);
    }
    trace("db: pragmas");
    char pragmas[120];
    snprintf(pragmas, sizeof pragmas, "PRAGMA journal_mode=DELETE; PRAGMA synchronous=%s; PRAGMA foreign_keys=ON;", sync);
    if (sqlite3_exec(db, pragmas, NULL, NULL, NULL) != SQLITE_OK) {
        snprintf(why, sizeof why, "can't read the chat database (%s: %s)", sqlite3_errmsg(db), sqlite_said);
        fail(why);
    }
    trace("db: schema");
    /* columns server.py adds over time: refuse an old database instead of half-working */
    static const char *need[] = {"SELECT pending, deleted, deco, avhash, muted_until FROM users",
                                 "SELECT edited, file_id FROM messages", "SELECT 1 FROM blocks, room_roles, user_roles, ip_bans", NULL};
    for (int i = 0; need[i]; i++) {
        sqlite3_stmt *st;
        if (sqlite3_prepare_v2(db, need[i], -1, &st, NULL) != SQLITE_OK) {
            snprintf(why, sizeof why, "the chat database is from an old server - update it and hand over again (%s)",
                     sqlite3_errmsg(db));
            fail(why);
        }
        sqlite3_finalize(st);
    }
    trace("db: ok");
}

static int listen_on(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 32)) { close(fd); return -1; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

int main(int argc, char **argv) {
    int port = 55556;
#ifndef EMBER_PS4
    if (argc > 1) DATA_DIR = argv[1];
    if (argc > 2) port = atoi(argv[2]);
#else
    (void)argc; (void)argv;
    mkdir(DATA_DIR, 0777);
#endif
    rename(path("log.txt"), path("log.prev.txt"));
    trace("start, version " SERVER_VERSION);
    signal_ignore_pipe();
    wait_for_handover();
    open_db();
    trace("snapshot");
    snapshot();
    trace("listen");
    int lfd = listen_on(port);
    if (lfd < 0) fail("couldn't open the server's port");
    trace("running on port %d", port);
    notify("Ember server is running on port %d", port);
    double next_snap = now() + SNAPSHOT_EVERY;
    struct pollfd pf[MAX_SESSIONS + 1];
    int idx[MAX_SESSIONS + 1];
    while (1) {
        int n = 0, timeout = 1000;
        pf[n].fd = lfd; pf[n].events = POLLIN; idx[n++] = -1;
        double t = now();
        for (int i = 0; i < MAX_SESSIONS; i++) {
            Session *s = sessions[i];
            if (!s) continue;
            if (s->dead || (s->closing && !s->outlen) || (!s->uid && !s->closing && t > s->login_deadline)) { drop(i); continue; }
            pf[n].fd = s->fd;
            pf[n].events = (s->closing || t < s->busy_until ? 0 : POLLIN) | (s->outlen ? POLLOUT : 0);
            if (t < s->busy_until) {
                int ms = (int)((s->busy_until - t) * 1000) + 1;
                if (ms < timeout) timeout = ms;
            }
            idx[n++] = i;
        }
        if (poll(pf, (nfds_t)n, timeout) < 0 && errno != EINTR) break;
        for (int k = 0; k < n; k++) {
            if (idx[k] < 0) { if (pf[k].revents & POLLIN) accept_one(lfd); continue; }
            Session *s = sessions[idx[k]];
            if (!s) continue;
            if (pf[k].revents & (POLLERR | POLLHUP | POLLNVAL)) s->dead = 1;
            if (pf[k].revents & POLLIN) {
                static char buf[65536];            /* off the stack: the PS4 gives apps a small one */
                ssize_t r = recv(s->fd, buf, sizeof buf, 0);
                if (r <= 0) { if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) s->dead = 1; }
                else {
                    if (s->inlen + (size_t)r > s->incap) {
                        s->incap = (s->inlen + (size_t)r) * 2;
                        s->in = realloc(s->in, s->incap);
                    }
                    memcpy(s->in + s->inlen, buf, (size_t)r);
                    s->inlen += (size_t)r;
                }
            }
            if (!s->dead) process_input(s);                 /* also lines held back by busy_until */
            if (s->outlen && !s->dead) {
                ssize_t w = send(s->fd, s->out, s->outlen, MSG_NOSIGNAL_FLAG);
                if (w > 0) { memmove(s->out, s->out + w, s->outlen - (size_t)w); s->outlen -= (size_t)w; }
                else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) s->dead = 1;
            }
        }
        /* output queued for others while handling this round goes out on the next poll */
        if (dirty && now() > next_snap) { snapshot(); next_snap = now() + SNAPSHOT_EVERY; }
    }
    return 0;
}
