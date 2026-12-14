/*
 * agenticket - Local, git-friendly, zero-dependency ticket CLI for AI agents.
 *
 * Storage: one Markdown file per ticket in .tickets/<id>.md with YAML-like
 * key: value frontmatter and an append-only ## Log section.
 * Concurrency: POSIX fcntl(F_SETLKW) file locking + atomic temp-file rename.
 * Reliability: time-to-live (TTL) claim leases + optional same-host PID checks
 * + claim tokens to prevent stale/crashed zombie agents from corrupting work.
 *
 * Build anywhere with a C99 compiler:
 *   cc -std=c99 -O2 -Wall -Wextra -Werror agenticket.c -o agenticket
 */

#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE   700  /* realpath() */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <libgen.h>
#include <locale.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <wchar.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#define AGENTICKET_VERSION "0.1.0"
#define DEFAULT_TTL_SEC    1800  /* 30 minutes */
#define MAX_PATH_BUF       4096
#define MAX_FIELD_LEN      512
#define MAX_SMALL_LEN      128
#define MAX_TAGS           32
#define MAX_TAG_LEN        64
#define MAX_EVIDENCE       256

/* ============================================================================
 * Dynamic String Buffer
 * ============================================================================ */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->data = NULL;
    sb->len  = 0;
    sb->cap  = 0;
}

static void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len  = 0;
    sb->cap  = 0;
}

static void sb_reserve(StrBuf *sb, size_t extra) {
    size_t needed = sb->len + extra + 1;
    if (needed <= sb->cap) return;
    size_t new_cap = sb->cap ? sb->cap : 256;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            fprintf(stderr, "agenticket: out of memory\n");
            exit(1);
        }
        new_cap *= 2;
    }
    char *p = realloc(sb->data, new_cap);
    if (!p) {
        fprintf(stderr, "agenticket: out of memory\n");
        exit(1);
    }
    sb->data = p;
    sb->cap  = new_cap;
    if (sb->len == 0) sb->data[0] = '\0';
}

static void sb_append_mem(StrBuf *sb, const char *s, size_t n) {
    sb_reserve(sb, n);
    if (n > 0) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append(StrBuf *sb, const char *s) {
    if (!s) return;
    sb_append_mem(sb, s, strlen(s));
}

static void sb_append_char(StrBuf *sb, char c) {
    sb_reserve(sb, 1);
    sb->data[sb->len++] = c;
    sb->data[sb->len]   = '\0';
}

static void sb_append_json_str(StrBuf *sb, const char *s) {
    sb_append_char(sb, '"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            switch (c) {
                case '"':  sb_append(sb, "\\\""); break;
                case '\\': sb_append(sb, "\\\\"); break;
                case '\b': sb_append(sb, "\\b");  break;
                case '\f': sb_append(sb, "\\f");  break;
                case '\n': sb_append(sb, "\\n");  break;
                case '\r': sb_append(sb, "\\r");  break;
                case '\t': sb_append(sb, "\\t");  break;
                default:
                    if (c < 0x20) {
                        char esc[8];
                        snprintf(esc, sizeof(esc), "\\u%04x", (unsigned int)c);
                        sb_append(sb, esc);
                    } else {
                        sb_append_char(sb, (char)c);
                    }
                    break;
            }
        }
    }
    sb_append_char(sb, '"');
}

/* ============================================================================
 * Utilities: Strings, Time, Duration, Random Hex
 * ============================================================================ */

static void copy_str(char *dst, size_t dst_size, const char *src) {
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_size) len = dst_size - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/* Strip CR/LF and trim leading/trailing whitespace for single-line header fields. */
static void sanitize_line(char *dst, size_t dst_size, const char *src) {
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (*src && isspace((unsigned char)*src)) src++;
    size_t j = 0;
    for (const char *p = src; *p && j + 1 < dst_size; p++) {
        if (*p == '\r' || *p == '\n') {
            if (j > 0 && dst[j - 1] != ' ') dst[j++] = ' ';
        } else {
            dst[j++] = *p;
        }
    }
    while (j > 0 && isspace((unsigned char)dst[j - 1])) j--;
    dst[j] = '\0';
}

static bool is_valid_slug(const char *s) {
    if (!s || !*s) return false;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '-' || c == '_')) return false;
    }
    return true;
}

static bool is_valid_id(const char *id) {
    if (!id || !*id) return false;
    if (strlen(id) > 64) return false;
    if (strcmp(id, ".") == 0 || strcmp(id, "..") == 0) return false;
    return is_valid_slug(id);
}

static uint64_t fnv1a64_update(uint64_t h, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 0x100000001b3ULL;
    }
    return h;
}

/* Opaque, stable per-machine id for claimed_host: never the raw hostname. */
static void get_local_host_id(char *buf, size_t size) {
    char host[256];
    if (gethostname(host, sizeof(host)) != 0) host[0] = '\0';
    host[sizeof(host) - 1] = '\0';

    char machine_id[256];
    machine_id[0] = '\0';
    FILE *f = fopen("/etc/machine-id", "r");
    if (f) {
        if (!fgets(machine_id, sizeof(machine_id), f)) machine_id[0] = '\0';
        fclose(f);
    }
    machine_id[strcspn(machine_id, "\r\n")] = '\0';

    uint64_t h = 0xcbf29ce484222325ULL;
    h = fnv1a64_update(h, "agenticket-host-v1\n");
    h = fnv1a64_update(h, host);
    h = fnv1a64_update(h, "\n");
    h = fnv1a64_update(h, machine_id);
    snprintf(buf, size, "host-%012llx", (unsigned long long)(h >> 16));
}

static void get_default_actor(char *buf, size_t size) {
    const char *env = getenv("AGENTICKET_AGENT");
    if (env && *env) {
        sanitize_line(buf, size, env);
        if (buf[0]) return;
    }
    copy_str(buf, size, "agent");
}

/* Howard Hinnant's civil date to days since 1970-01-01 (pure portable C99 UTC). */
static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? (unsigned)-3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void format_iso8601(time_t t, char *buf, size_t size) {
    if (t <= 0 || size == 0) {
        if (size > 0) buf[0] = '\0';
        return;
    }
    struct tm tm_utc;
    if (!gmtime_r(&t, &tm_utc)) {
        buf[0] = '\0';
        return;
    }
    if (strftime(buf, size, "%Y-%m-%dT%H:%M:%SZ", &tm_utc) == 0) {
        buf[0] = '\0';
    }
}

static time_t parse_iso8601(const char *s) {
    if (!s || !*s) return 0;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sc = 0;
    if (sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sc) != 6) {
        return 0;
    }
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 ||
        mi < 0 || mi > 59 || sc < 0 || sc > 60) {
        return 0;
    }
    int64_t days = days_from_civil(y, (unsigned)mo, (unsigned)d);
    int64_t sec  = days * 86400LL + h * 3600LL + mi * 60LL + sc;
    return (time_t)sec;
}

/* Parse durations like "30m", "1h", "1h30m", "90s", "2d", or plain seconds "600". */
static bool parse_duration(const char *s, int64_t *out_sec) {
    if (!s || !*s) return false;
    const char *p = s;
    int64_t total = 0;
    bool any = false;

    while (*p) {
        if (!isdigit((unsigned char)*p)) return false;
        int64_t val = 0;
        while (isdigit((unsigned char)*p)) {
            if (val > 1000000000LL) return false;
            val = val * 10 + (*p - '0');
            p++;
        }
        any = true;
        int64_t mult = 1;
        if (*p == '\0') {
            mult = 1;
        } else if (*p == 's' || *p == 'S') {
            mult = 1;
            p++;
        } else if (*p == 'm' || *p == 'M') {
            mult = 60;
            p++;
        } else if (*p == 'h' || *p == 'H') {
            mult = 3600;
            p++;
        } else if (*p == 'd' || *p == 'D') {
            mult = 86400;
            p++;
        } else {
            return false;
        }
        total += val * mult;
    }
    if (!any || total <= 0) return false;
    *out_sec = total;
    return true;
}

static void format_duration_short(int64_t sec, char *buf, size_t size) {
    if (sec < 0) sec = 0;
    if (sec >= 86400 && sec % 86400 == 0) {
        snprintf(buf, size, "%lldd", (long long)(sec / 86400));
    } else if (sec >= 3600 && sec % 3600 == 0) {
        snprintf(buf, size, "%lldh", (long long)(sec / 3600));
    } else if (sec >= 60 && sec % 60 == 0) {
        snprintf(buf, size, "%lldm", (long long)(sec / 60));
    } else if (sec >= 3600) {
        snprintf(buf, size, "%lldh%lldm", (long long)(sec / 3600), (long long)((sec % 3600) / 60));
    } else if (sec >= 60) {
        snprintf(buf, size, "%lldm%llds", (long long)(sec / 60), (long long)(sec % 60));
    } else {
        snprintf(buf, size, "%llds", (long long)sec);
    }
}

static void random_hex(char *buf, size_t hex_len) {
    static const char digits[] = "0123456789abcdef";
    unsigned char raw[32];
    size_t bytes_needed = (hex_len + 1) / 2;
    if (bytes_needed > sizeof(raw)) bytes_needed = sizeof(raw);

    bool got_rand = false;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t off = 0;
        while (off < bytes_needed) {
            ssize_t r = read(fd, raw + off, bytes_needed - off);
            if (r <= 0) break;
            off += (size_t)r;
        }
        close(fd);
        if (off == bytes_needed) got_rand = true;
    }
    if (!got_rand) {
        static uint64_t counter = 0;
        uint64_t seed = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 16) ^ (++counter * 0x9e3779b97f4a7c15ULL);
        for (size_t i = 0; i < bytes_needed; i++) {
            seed ^= seed >> 12;
            seed ^= seed << 25;
            seed ^= seed >> 27;
            raw[i] = (unsigned char)((seed * 0x2545F4914F6CDD1DULL) >> 56);
        }
    }
    for (size_t i = 0; i < hex_len; i++) {
        unsigned char b = raw[i / 2];
        buf[i] = digits[(i % 2 == 0) ? (b >> 4) : (b & 0x0f)];
    }
    buf[hex_len] = '\0';
}

/* ============================================================================
 * Ticket Data Model
 * ============================================================================ */

typedef enum {
    STATUS_OPEN = 0,
    STATUS_IN_PROGRESS,
    STATUS_DONE,
    STATUS_CANCELLED
} TicketStatus;

typedef enum {
    PRIO_LOW = 0,
    PRIO_MEDIUM,
    PRIO_HIGH,
    PRIO_CRITICAL
} TicketPriority;

typedef struct {
    char id[65];
    const char *status; /* Resolved on demand, never persisted. */
} Dependency;

typedef struct {
    Dependency *items;
    size_t count;
} Dependencies;

static bool add_dependency(Dependencies *deps, const char *s, size_t len) {
    Dependency d = {0};
    if (len >= sizeof(d.id) || memchr(s, '\0', len)) return false;
    memcpy(d.id, s, len);
    if (!is_valid_id(d.id)) return false;
    for (size_t i = 0; i < deps->count; i++)
        if (strcmp(deps->items[i].id, d.id) == 0) return true;
    Dependency *items = realloc(deps->items, (deps->count + 1) * sizeof(d));
    if (!items) return false;
    deps->items = items;
    items[deps->count++] = d;
    return true;
}

static bool parse_dependencies(Dependencies *deps, const char *s, size_t len) {
    if (!len) return true;
    for (;;) {
        const char *comma = memchr(s, ',', len);
        size_t n = comma ? (size_t)(comma - s) : len;
        if (!add_dependency(deps, s, n)) return false;
        if (!comma) return true;
        len -= n + 1;
        s = comma + 1;
        while (len && *s == ' ') { s++; len--; }
    }
}

typedef struct {
    char           id[MAX_SMALL_LEN];
    char           type[MAX_SMALL_LEN];
    TicketStatus   status;
    TicketPriority priority;
    char           title[MAX_FIELD_LEN];
    time_t         created_at;
    time_t         updated_at;
    char           created_by[MAX_SMALL_LEN];
    char           model[MAX_SMALL_LEN];

    /* Lease / claim state */
    char           claimed_by[MAX_SMALL_LEN];
    char           claimed_host[MAX_SMALL_LEN];
    long           claimed_pid;
    char           claim_token[MAX_SMALL_LEN];
    char           assignment_id[17]; /* Public correlation ID, independent of the claim secret. */
    time_t         claimed_at;
    time_t         lease_until;
    char           workspace_branch[MAX_FIELD_LEN];
    char           handoff_reason[32];
    char           handoff_by[MAX_SMALL_LEN];

    /* Tags */
    char           tags[MAX_TAGS][MAX_TAG_LEN];
    int            tag_count;
    Dependencies   deps;

    /* Content */
    StrBuf         body;
    StrBuf         log;

    /* Computed (not persisted) */
    bool           lease_expired;
    char           expired_reason[32];
} Ticket;

static void ticket_init(Ticket *t) {
    memset(t, 0, sizeof(*t));
    copy_str(t->type, sizeof(t->type), "task");
    t->status   = STATUS_OPEN;
    t->priority = PRIO_MEDIUM;
    sb_init(&t->body);
    sb_init(&t->log);
}

static void ticket_free(Ticket *t) {
    free(t->deps.items);
    sb_free(&t->body);
    sb_free(&t->log);
}

static const char *status_to_str(TicketStatus s) {
    switch (s) {
        case STATUS_OPEN:        return "open";
        case STATUS_IN_PROGRESS: return "in_progress";
        case STATUS_DONE:        return "done";
        case STATUS_CANCELLED:   return "cancelled";
    }
    return "open";
}

static bool str_to_status(const char *s, TicketStatus *out) {
    if (!s) return false;
    if (strcmp(s, "open") == 0)        { *out = STATUS_OPEN;        return true; }
    if (strcmp(s, "in_progress") == 0) { *out = STATUS_IN_PROGRESS; return true; }
    if (strcmp(s, "done") == 0 || strcmp(s, "closed") == 0) {
        *out = STATUS_DONE;
        return true;
    }
    if (strcmp(s, "cancelled") == 0 || strcmp(s, "canceled") == 0) {
        *out = STATUS_CANCELLED;
        return true;
    }
    return false;
}

static const char *prio_to_str(TicketPriority p) {
    switch (p) {
        case PRIO_LOW:      return "low";
        case PRIO_MEDIUM:   return "medium";
        case PRIO_HIGH:     return "high";
        case PRIO_CRITICAL: return "critical";
    }
    return "medium";
}

static bool str_to_prio(const char *s, TicketPriority *out) {
    if (!s) return false;
    if (strcmp(s, "low") == 0)      { *out = PRIO_LOW;      return true; }
    if (strcmp(s, "medium") == 0 || strcmp(s, "med") == 0) {
        *out = PRIO_MEDIUM;
        return true;
    }
    if (strcmp(s, "high") == 0)     { *out = PRIO_HIGH;     return true; }
    if (strcmp(s, "critical") == 0 || strcmp(s, "crit") == 0) {
        *out = PRIO_CRITICAL;
        return true;
    }
    return false;
}

static void ticket_add_tag(Ticket *t, const char *raw) {
    if (!raw || !*raw) return;
    char buf[MAX_TAG_LEN];
    sanitize_line(buf, sizeof(buf), raw);
    for (char *p = buf; *p; p++) {
        *p = (char)tolower((unsigned char)*p);
    }
    if (!buf[0]) return;
    for (int i = 0; i < t->tag_count; i++) {
        if (strcmp(t->tags[i], buf) == 0) return;
    }
    if (t->tag_count < MAX_TAGS) {
        copy_str(t->tags[t->tag_count++], MAX_TAG_LEN, buf);
    }
}

static void ticket_add_tags_csv(Ticket *t, const char *csv) {
    if (!csv) return;
    const char *p = csv;
    while (*p) {
        while (isspace((unsigned char)*p)) p++;
        const char *comma = strchr(p, ',');
        char tmp[MAX_TAG_LEN];
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
        memcpy(tmp, p, len);
        tmp[len] = '\0';
        ticket_add_tag(t, tmp);
        if (!comma) break;
        p = comma + 1;
    }
}

static void ticket_remove_tag(Ticket *t, const char *raw) {
    if (!raw || !*raw) return;
    char buf[MAX_TAG_LEN];
    sanitize_line(buf, sizeof(buf), raw);
    for (char *p = buf; *p; p++) *p = (char)tolower((unsigned char)*p);
    for (int i = 0; i < t->tag_count; i++) {
        if (strcmp(t->tags[i], buf) == 0) {
            for (int j = i; j + 1 < t->tag_count; j++) {
                copy_str(t->tags[j], MAX_TAG_LEN, t->tags[j + 1]);
            }
            t->tag_count--;
            return;
        }
    }
}

static bool ticket_has_tag(const Ticket *t, const char *tag) {
    if (!tag || !*tag) return false;
    for (int i = 0; i < t->tag_count; i++) {
        if (strcmp(t->tags[i], tag) == 0) return true;
    }
    return false;
}

/* Only this explicit type is executable work. A bug may mention or add tests. */
static bool test_ticket(const Ticket *t) {
    return !strcmp(t->type, "test");
}

/* Shared by the dashboard, dispatch scan and locked claim. An isolated
 * machine is selected by the operator. Tags on coding work are descriptive. */
typedef enum { QUEUE_CODE, QUEUE_TEST, QUEUE_ISOLATED } WorkerQueue;

static WorkerQueue ticket_queue(const Ticket *t) {
    if (!test_ticket(t)) return QUEUE_CODE;
    return ticket_has_tag(t, "isolated") ? QUEUE_ISOLATED : QUEUE_TEST;
}

static WorkerQueue manual_queue(const char *type, const char *tag) {
    if (!type || strcmp(type, "test")) return QUEUE_CODE;
    return tag && !strcmp(tag, "isolated") ? QUEUE_ISOLATED : QUEUE_TEST;
}

static void ticket_clear_claim(Ticket *t) {
    t->claimed_by[0]   = '\0';
    t->claimed_host[0] = '\0';
    t->claimed_pid     = 0;
    t->claim_token[0]  = '\0';
    if (strcmp(t->handoff_reason, "blocked")) t->assignment_id[0] = '\0';
    t->claimed_at      = 0;
    t->lease_until     = 0;
}

static void ticket_append_log(Ticket *t, time_t now, const char *actor, const char *msg) {
    char ts[32];
    format_iso8601(now, ts, sizeof(ts));
    char clean_actor[MAX_SMALL_LEN];
    /* A completion report may contain evidence for many requirements. */
    StrBuf clean_msg = {0};
    sb_reserve(&clean_msg, msg ? strlen(msg) : 0);
    sanitize_line(clean_actor, sizeof(clean_actor), (actor && *actor) ? actor : "system");
    sanitize_line(clean_msg.data, clean_msg.cap, msg ? msg : "");

    if (t->log.len > 0 && t->log.data[t->log.len - 1] != '\n') {
        sb_append_char(&t->log, '\n');
    }
    sb_append(&t->log, "- ");
    sb_append(&t->log, ts);
    sb_append(&t->log, " [");
    sb_append(&t->log, clean_actor);
    sb_append(&t->log, "] ");
    sb_append(&t->log, clean_msg.data);
    sb_free(&clean_msg);
    sb_append_char(&t->log, '\n');
}

static void ticket_log_dependencies(Ticket *t, time_t now, const char *actor, const char *action) {
    StrBuf change = {0};
    sb_append(&change, action);
    for (size_t i = 0; i < t->deps.count; i++) {
        sb_append(&change, i ? ", " : " ");
        sb_append(&change, t->deps.items[i].id);
    }
    if (!t->deps.count) sb_append(&change, " (none)");
    ticket_append_log(t, now, actor, change.data);
    sb_free(&change);
}

static void ticket_record_handoff(Ticket *t, const char *reason) {
    copy_str(t->handoff_reason, sizeof(t->handoff_reason), reason);
    copy_str(t->handoff_by, sizeof(t->handoff_by), t->claimed_by);
}

/* Find real progress entries, stopping at the most recent closed cycle. */
static void ticket_last_note(const Ticket *t, StrBuf *note) {
    const char *start = t->log.data;
    if (!start) return;
    for (const char *end = start + t->log.len; end > start;) {
        while (end > start && end[-1] == '\n') end--;
        const char *line = end;
        while (line > start && line[-1] != '\n') line--;
        const char *msg = line;
        while (end - msg >= 2 && !(msg[0] == ']' && msg[1] == ' ')) msg++;
        if (end - msg >= 2) {
            msg += 2;
            size_t len = (size_t)(end - msg);
            size_t verb = 0;
            while (verb < len && msg[verb] != ':') verb++;
            if ((verb == 4 && !memcmp(msg, "done", 4)) ||
                (verb == 6 && (!memcmp(msg, "cancel", 6) || !memcmp(msg, "reopen", 6)))) return;
            if ((len > 6 && !memcmp(msg, "note: ", 6)) ||
                (len > 9 && !memcmp(msg, "release: ", 9))) {
                if (end - line >= 2 && !memcmp(line, "- ", 2)) line += 2;
                sb_append_mem(note, line, (size_t)(end - line));
                return;
            }
        }
        end = line;
    }
}

/* Evaluate lazy expiration against current time and local PID liveness. */
static void ticket_eval_lease(Ticket *t, time_t now, const char *local_host) {
    t->lease_expired = false;
    t->expired_reason[0] = '\0';

    if (t->status != STATUS_IN_PROGRESS) return;

    if (t->lease_until > 0 && now >= t->lease_until) {
        t->lease_expired = true;
        copy_str(t->expired_reason, sizeof(t->expired_reason), "lease_expired");
        return;
    }

    if (t->claimed_pid > 0 && t->claimed_host[0] && local_host &&
        strcmp(t->claimed_host, local_host) == 0) {
        if (kill((pid_t)t->claimed_pid, 0) == -1 && errno == ESRCH) {
            t->lease_expired = true;
            copy_str(t->expired_reason, sizeof(t->expired_reason), "pid_dead");
            return;
        }
    }
}

static TicketStatus ticket_effective_status(const Ticket *t) {
    if (t->status == STATUS_IN_PROGRESS && t->lease_expired) {
        return STATUS_OPEN;
    }
    return t->status;
}

static bool dependencies_done(const Ticket *t) {
    for (size_t i = 0; i < t->deps.count; i++)
        if (strcmp(t->deps.items[i].status, "done") != 0) return false;
    return true;
}

static bool ticket_is_available(const Ticket *t) {
    return ticket_effective_status(t) == STATUS_OPEN && dependencies_done(t);
}

static bool status_is_active(TicketStatus status) {
    return status == STATUS_OPEN || status == STATUS_IN_PROGRESS;
}

/* ============================================================================
 * File I/O, Directory Discovery, POSIX Locking
 * ============================================================================ */

static bool path_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static bool is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool ensure_dir(const char *path) {
    if (is_dir(path)) return true;
    char tmp[MAX_PATH_BUF];
    copy_str(tmp, sizeof(tmp), path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (!is_dir(tmp) && mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    if (!is_dir(tmp) && mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

/* A published write still returns its ticket ID or token, even if the directory sync failed. */
static bool durability_unconfirmed;

static int sync_fd(int fd) {
    int rc;
    do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
    return rc;
}

static bool write_file_atomic_mode(const char *path, const char *data, size_t len, mode_t mode) {
    char tmp_path[MAX_PATH_BUF];
    char rand_sfx[9];
    random_hex(rand_sfx, 8);
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%s",
                     path, (long)getpid(), rand_sfx);
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) return false;

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, mode);
    if (fd < 0) return false;

    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp_path);
            return false;
        }
        off += (size_t)w;
    }
    if (sync_fd(fd) != 0) {
        close(fd);
        unlink(tmp_path);
        return false;
    }
    if (close(fd) != 0) {
        unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return false;
    }
    /* tmp_path is no longer needed; dirname may modify it. */
    int dir_fd = open(dirname(tmp_path), O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0 || sync_fd(dir_fd) != 0) {
        fprintf(stderr, "agenticket: %s is visible, but crash durability is unconfirmed: %s\n",
                path, strerror(errno));
        durability_unconfirmed = true;
    }
    if (dir_fd >= 0) close(dir_fd);
    return true;
}

static bool write_file_atomic(const char *path, const char *data, size_t len) {
    return write_file_atomic_mode(path, data, len, 0644);
}

static bool read_entire_file(const char *path, StrBuf *out) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        sb_append_mem(out, buf, n);
    }
    bool err = ferror(f) != 0;
    fclose(f);
    return !err;
}

static bool read_stdin_all(StrBuf *out) {
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) {
        sb_append_mem(out, buf, n);
    }
    return ferror(stdin) == 0;
}

static bool init_tickets_dir(const char *dir) {
    if (!ensure_dir(dir)) return false;
    char gi_path[MAX_PATH_BUF];
    int n = snprintf(gi_path, sizeof(gi_path), "%s/.gitignore", dir);
    if (n < 0 || (size_t)n >= sizeof(gi_path)) return false;
    if (!path_exists(gi_path)) {
        const char *gi = ".lock\n*.tmp.*\n";
        if (!write_file_atomic(gi_path, gi, strlen(gi))) return false;
    }
    return true;
}

static char linked_worktree_root[MAX_PATH_BUF];

/* A .git file can also belong to a submodule or separate-git-dir checkout.
 * Only a linked worktree has a private gitdir containing commondir. */
static bool resolve_gitfile_store(const char *root, char *out, size_t size) {
    FILE *git = popen("d=$(git rev-parse --absolute-git-dir) && "
                      "{ test ! -f \"$d/commondir\" || "
                      "git rev-parse --path-format=absolute --git-common-dir; }", "r");
    if (!git) return false;
    char common[MAX_PATH_BUF];
    size_t n = fread(common, 1, sizeof(common), git);
    bool ok = !ferror(git);
    if (pclose(git) != 0 || !ok) return false;
    if (!n) return true;
    if (n == sizeof(common) || common[0] != '/' || common[n - 1] != '\n') return false;
    common[--n] = '\0';
    if (n >= 5 && strcmp(common + n - 5, "/.git") == 0) common[n - 5] = '\0';
    int len = snprintf(out, size, "%s/.tickets", common);
    if (len < 0 || (size_t)len >= size) return false;
    copy_str(linked_worktree_root, sizeof(linked_worktree_root), root);
    return true;
}

/* Use the nearest store without crossing a Git root; init targets the project root. */
static bool discover_tickets_dir(bool for_init, char *out_dir, size_t out_size, bool *existed) {
    *existed = false;
    char cwd[MAX_PATH_BUF];
    if (!getcwd(cwd, sizeof(cwd))) return false;

    char cur[MAX_PATH_BUF];
    copy_str(cur, sizeof(cur), cwd);
    for (;;) {
        const char *prefix = cur[1] ? cur : "";
        int n = snprintf(out_dir, out_size, "%s/.tickets", prefix);
        if (n < 0 || (size_t)n >= out_size) return false;

        char git_path[MAX_PATH_BUF];
        n = snprintf(git_path, sizeof(git_path), "%s/.git", prefix);
        struct stat st;
        if (n > 0 && (size_t)n < sizeof(git_path) && stat(git_path, &st) == 0) {
            if (S_ISREG(st.st_mode)) {
                if (!resolve_gitfile_store(cur, out_dir, out_size)) return false;
                *existed = is_dir(out_dir);
                return true;
            }
            if (S_ISDIR(st.st_mode) && (size_t)n + sizeof("/HEAD") <= sizeof(git_path)) {
                memcpy(git_path + n, "/HEAD", sizeof("/HEAD"));
                if (path_exists(git_path)) {
                    *existed = is_dir(out_dir);
                    return true;
                }
            }
        }
        if (!for_init && is_dir(out_dir)) {
            *existed = true;
            return true;
        }

        if (!cur[1]) break;
        char *slash = strrchr(cur, '/');
        slash[slash == cur ? 1 : 0] = '\0';
    }

    int n = snprintf(out_dir, out_size, "%s/.tickets", cwd[1] ? cwd : "");
    return n >= 0 && (size_t)n < out_size;
}

static bool resolve_tickets_dir(const char *opt_dir, bool for_init, char *out_dir,
                                size_t out_size, bool *existed) {
    const char *dir = opt_dir && *opt_dir ? opt_dir : getenv("AGENTICKET_DIR");
    if (!dir || !*dir) return discover_tickets_dir(for_init, out_dir, out_size, existed);
    int n = snprintf(out_dir, out_size, "%s", dir);
    if (n < 0 || (size_t)n >= out_size) return false;
    *existed = is_dir(out_dir);
    return true;
}

/* ============================================================================
 * Local Path Rewriting (keeps machine-local absolute paths out of tickets)
 * ============================================================================ */

#define MAX_PATH_PREFIXES 4

typedef struct {
    char   path[MAX_PATH_BUF];
    size_t len;
    bool   is_root;
} PathPrefix;

typedef struct {
    PathPrefix prefixes[MAX_PATH_PREFIXES];
    int        count;
} PathRewriter;

static bool is_ascii_alnum(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static bool is_path_char(unsigned char c) {
    return c >= 0x80 || is_ascii_alnum(c) || (c != '\0' && strchr("_-.~+@%", c) != NULL);
}

/* True if a path match may start right after this byte. */
static bool is_path_left_boundary(unsigned char c) {
    return c >= 0x80 || !(is_ascii_alnum(c) || strchr("_-./~\\+@%", c) != NULL);
}

static void path_rewriter_add(PathRewriter *rw, const char *path, bool is_root) {
    if (!path || path[0] != '/' || rw->count >= MAX_PATH_PREFIXES) return;
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;
    if (len <= 1 || len >= MAX_PATH_BUF) return;
    PathPrefix *p = &rw->prefixes[rw->count++];
    memcpy(p->path, path, len);
    p->path[len] = '\0';
    p->len       = len;
    p->is_root   = is_root;
}

/* ROOT is the realpath of the directory containing the store; HOME is $HOME. */
static void path_rewriter_init(PathRewriter *rw, const char *tickets_dir) {
    rw->count = 0;
    path_rewriter_add(rw, linked_worktree_root, true);

    char parent[MAX_PATH_BUF];
    copy_str(parent, sizeof(parent), tickets_dir);
    size_t len = strlen(parent);
    while (len > 0 && parent[len - 1] == '/') parent[--len] = '\0';
    if (len > 0) {
        char *slash = strrchr(parent, '/');
        if (!slash) copy_str(parent, sizeof(parent), ".");
        else slash[slash == parent ? 1 : 0] = '\0';
        char *root = realpath(parent, NULL);
        if (root) {
            if (strcmp(root, "/") != 0) path_rewriter_add(rw, root, true);
            free(root);
        }
    }

    const char *home = getenv("HOME");
    if (!home || home[0] != '/') return;
    char home_clean[MAX_PATH_BUF];
    copy_str(home_clean, sizeof(home_clean), home);
    len = strlen(home_clean);
    while (len > 1 && home_clean[len - 1] == '/') home_clean[--len] = '\0';
    if (len <= 1) return;
    path_rewriter_add(rw, home_clean, false);
    char *real_home = realpath(home_clean, NULL);
    if (real_home) {
        if (strcmp(real_home, home_clean) != 0) path_rewriter_add(rw, real_home, false);
        free(real_home);
    }
}

typedef enum { PATH_NO_MATCH = 0, PATH_SUB, PATH_BARE, PATH_PUNCT } PathMatchKind;

static PathMatchKind path_match_at(const char *s, const PathPrefix *p) {
    if (strncmp(s, p->path, p->len) != 0) return PATH_NO_MATCH;
    unsigned char c = (unsigned char)s[p->len];
    if (c == '/') return PATH_SUB;
    if (c == '\0' || !is_path_char(c)) return PATH_BARE;
    if (c == '.') {
        unsigned char next = (unsigned char)s[p->len + 1];
        if (next == '\0' || (!is_path_char(next) && next != '/')) return PATH_PUNCT;
    }
    return PATH_NO_MATCH;
}

/* Append src to out with ROOT paths made relative and HOME paths shown as ~. */
static void rewrite_local_paths(const PathRewriter *rw, const char *src, StrBuf *out) {
    if (!src) return;
    size_t i = 0;
    while (src[i]) {
        const PathPrefix *best = NULL;
        PathMatchKind best_kind = PATH_NO_MATCH;
        if (src[i] == '/' && (i == 0 || is_path_left_boundary((unsigned char)src[i - 1]))) {
            for (int k = 0; k < rw->count; k++) {
                const PathPrefix *p = &rw->prefixes[k];
                if (best && (p->len < best->len ||
                             (p->len == best->len && (best->is_root || !p->is_root)))) {
                    continue;
                }
                PathMatchKind kind = path_match_at(src + i, p);
                if (kind == PATH_NO_MATCH) continue;
                best      = p;
                best_kind = kind;
            }
        }
        if (!best) {
            sb_append_char(out, src[i++]);
            continue;
        }

        size_t j = i + best->len;
        if (best_kind == PATH_SUB) {
            while (src[j] == '/') j++;
            unsigned char next = (unsigned char)src[j];
            bool ends = next == '\0' || !is_path_char(next);
            sb_append(out, best->is_root ? (ends ? "./" : "") : "~/");
        } else if (best_kind == PATH_PUNCT) {
            sb_append(out, best->is_root ? "./" : "~");
        } else {
            sb_append(out, best->is_root ? "." : "~");
        }
        i = j;
    }
    if (!out->data) sb_append(out, "");
}

/* Rewrite a StrBuf in place. */
static void rewrite_local_paths_sb(const PathRewriter *rw, StrBuf *sb) {
    StrBuf tmp;
    sb_init(&tmp);
    rewrite_local_paths(rw, sb->data ? sb->data : "", &tmp);
    sb_free(sb);
    *sb = tmp;
}

/* Rewrite then sanitize a single-line field such as a title. */
static void rewrite_line(const PathRewriter *rw, char *dst, size_t dst_size, const char *src) {
    StrBuf tmp;
    sb_init(&tmp);
    rewrite_local_paths(rw, src ? src : "", &tmp);
    sanitize_line(dst, dst_size, tmp.data);
    sb_free(&tmp);
}

static int store_lock(const char *dir, bool wait) {
    char lock_path[MAX_PATH_BUF];
    int n = snprintf(lock_path, sizeof(lock_path), "%s/.lock", dir);
    if (n < 0 || (size_t)n >= sizeof(lock_path)) return -1;
    int fd = open(lock_path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) return -1;

    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type   = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start  = 0;
    fl.l_len    = 0;

    while (fcntl(fd, wait ? F_SETLKW : F_SETLK, &fl) == -1) {
        if (errno == EINTR) continue;
        close(fd);
        return -1;
    }
    return fd;
}

static int acquire_lock(const char *dir) {
    return store_lock(dir, true);
}

static void release_lock(int fd) {
    if (fd < 0) return;
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type   = F_UNLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start  = 0;
    fl.l_len    = 0;
    (void)fcntl(fd, F_SETLK, &fl);
    close(fd);
}

/* ============================================================================
 * Ticket Markdown Serialization & Parsing
 * ============================================================================ */

static bool ticket_file_path(const char *dir, const char *id, char *out, size_t out_size) {
    int n = snprintf(out, out_size, "%s/%s.md", dir, id);
    return n > 0 && (size_t)n < out_size;
}

static void serialize_ticket(const Ticket *t, StrBuf *out) {
    char ts[32];

    sb_append(out, "---\n");
    sb_append(out, "id: ");       sb_append(out, t->id); sb_append_char(out, '\n');
    sb_append(out, "type: ");     sb_append(out, t->type); sb_append_char(out, '\n');
    sb_append(out, "status: ");   sb_append(out, status_to_str(t->status)); sb_append_char(out, '\n');
    sb_append(out, "priority: "); sb_append(out, prio_to_str(t->priority)); sb_append_char(out, '\n');
    sb_append(out, "title: ");    sb_append(out, t->title); sb_append_char(out, '\n');

    format_iso8601(t->created_at, ts, sizeof(ts));
    sb_append(out, "created_at: "); sb_append(out, ts); sb_append_char(out, '\n');
    format_iso8601(t->updated_at, ts, sizeof(ts));
    sb_append(out, "updated_at: "); sb_append(out, ts); sb_append_char(out, '\n');

    if (t->created_by[0]) {
        sb_append(out, "created_by: "); sb_append(out, t->created_by); sb_append_char(out, '\n');
    }
    if (t->model[0]) {
        sb_append(out, "model: "); sb_append(out, t->model); sb_append_char(out, '\n');
    }
    if (t->claimed_by[0]) {
        sb_append(out, "claimed_by: "); sb_append(out, t->claimed_by); sb_append_char(out, '\n');
    }
    if (t->claimed_host[0]) {
        sb_append(out, "claimed_host: "); sb_append(out, t->claimed_host); sb_append_char(out, '\n');
    }
    if (t->claimed_pid > 0) {
        char pidbuf[32];
        snprintf(pidbuf, sizeof(pidbuf), "%ld", t->claimed_pid);
        sb_append(out, "claimed_pid: "); sb_append(out, pidbuf); sb_append_char(out, '\n');
    }
    if (t->claim_token[0]) {
        sb_append(out, "claim_token: "); sb_append(out, t->claim_token); sb_append_char(out, '\n');
    }
    if (t->assignment_id[0]) {
        sb_append(out, "assignment_id: "); sb_append(out, t->assignment_id); sb_append_char(out, '\n');
    }
    if (t->claimed_at > 0) {
        format_iso8601(t->claimed_at, ts, sizeof(ts));
        sb_append(out, "claimed_at: "); sb_append(out, ts); sb_append_char(out, '\n');
    }
    if (t->lease_until > 0) {
        format_iso8601(t->lease_until, ts, sizeof(ts));
        sb_append(out, "lease_until: "); sb_append(out, ts); sb_append_char(out, '\n');
    }
    if (t->workspace_branch[0]) {
        sb_append(out, "workspace_branch: "); sb_append(out, t->workspace_branch); sb_append_char(out, '\n');
    }
    if (t->handoff_reason[0]) {
        sb_append(out, "handoff_reason: "); sb_append(out, t->handoff_reason); sb_append_char(out, '\n');
        sb_append(out, "handoff_by: "); sb_append(out, t->handoff_by); sb_append_char(out, '\n');
    }
    if (t->tag_count > 0) {
        sb_append(out, "tags: ");
        for (int i = 0; i < t->tag_count; i++) {
            if (i > 0) sb_append(out, ", ");
            sb_append(out, t->tags[i]);
        }
        sb_append_char(out, '\n');
    }
    sb_append(out, "depends_on:");
    for (size_t i = 0; i < t->deps.count; i++) {
        sb_append(out, i ? ", " : " ");
        sb_append(out, t->deps.items[i].id);
    }
    sb_append_char(out, '\n');
    sb_append(out, "---\n");

    if (t->body.len > 0) {
        sb_append_char(out, '\n');
        /* Trim trailing newlines from body for canonical git diffs */
        size_t blen = t->body.len;
        while (blen > 0 && (t->body.data[blen - 1] == '\n' || t->body.data[blen - 1] == '\r')) {
            blen--;
        }
        sb_append_mem(out, t->body.data, blen);
        sb_append_char(out, '\n');
    }

    if (t->log.len > 0) {
        sb_append(out, "\n## Log\n");
        sb_append_mem(out, t->log.data, t->log.len);
        if (t->log.data[t->log.len - 1] != '\n') sb_append_char(out, '\n');
    }
}

/* Check if text after "## Log\n" consists only of "- " log lines and blank lines. */
static bool is_valid_log_section(const char *s) {
    const char *p = s;
    bool has_entry = false;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0 && p[len - 1] == '\r') len--;
        if (len > 0) {
            if (len < 2 || p[0] != '-' || p[1] != ' ') return false;
            has_entry = true;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return has_entry;
}

static bool parse_ticket_content(const char *content, const char *id, bool full, Ticket *t) {
    if (!content) return false;

    const char *p = content;
    if (strncmp(p, "---\n", 4) == 0) {
        p += 4;
    } else if (strncmp(p, "---\r\n", 5) == 0) {
        p += 5;
    } else {
        return false;
    }

    /* Parse frontmatter lines until closing "---" */
    bool found_end = false;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        size_t clean_len = (len > 0 && p[len - 1] == '\r') ? len - 1 : len;

        if (clean_len == 3 && strncmp(p, "---", 3) == 0) {
            p = nl ? nl + 1 : p + len;
            found_end = true;
            break;
        }

        const char *colon = memchr(p, ':', clean_len);
        if (colon) {
            size_t klen = (size_t)(colon - p);
            char key[64];
            if (klen < sizeof(key)) {
                memcpy(key, p, klen);
                key[klen] = '\0';
                const char *vstart = colon + 1;
                size_t vlen = clean_len - klen - 1;
                while (vlen > 0 && (*vstart == ' ' || *vstart == '\t')) {
                    vstart++;
                    vlen--;
                }
                if (strcmp(key, "depends_on") == 0 &&
                    !parse_dependencies(&t->deps, vstart, vlen)) return false;
                char val[MAX_TAGS * (MAX_TAG_LEN + 1)];
                if (vlen >= sizeof(val)) vlen = sizeof(val) - 1;
                memcpy(val, vstart, vlen);
                val[vlen] = '\0';

                if (strcmp(key, "id") == 0) {
                    copy_str(t->id, sizeof(t->id), val);
                } else if (strcmp(key, "type") == 0) {
                    copy_str(t->type, sizeof(t->type), val);
                } else if (strcmp(key, "status") == 0) {
                    (void)str_to_status(val, &t->status);
                } else if (strcmp(key, "priority") == 0) {
                    (void)str_to_prio(val, &t->priority);
                } else if (strcmp(key, "title") == 0) {
                    copy_str(t->title, sizeof(t->title), val);
                } else if (strcmp(key, "created_at") == 0) {
                    t->created_at = parse_iso8601(val);
                } else if (strcmp(key, "updated_at") == 0) {
                    t->updated_at = parse_iso8601(val);
                } else if (strcmp(key, "created_by") == 0) {
                    copy_str(t->created_by, sizeof(t->created_by), val);
                } else if (strcmp(key, "model") == 0) {
                    copy_str(t->model, sizeof(t->model), val);
                } else if (strcmp(key, "claimed_by") == 0) {
                    copy_str(t->claimed_by, sizeof(t->claimed_by), val);
                } else if (strcmp(key, "claimed_host") == 0) {
                    copy_str(t->claimed_host, sizeof(t->claimed_host), val);
                } else if (strcmp(key, "claimed_pid") == 0) {
                    t->claimed_pid = strtol(val, NULL, 10);
                } else if (strcmp(key, "claim_token") == 0) {
                    copy_str(t->claim_token, sizeof(t->claim_token), val);
                } else if (strcmp(key, "assignment_id") == 0) {
                    copy_str(t->assignment_id, sizeof(t->assignment_id), val);
                } else if (strcmp(key, "claimed_at") == 0) {
                    t->claimed_at = parse_iso8601(val);
                } else if (strcmp(key, "lease_until") == 0) {
                    t->lease_until = parse_iso8601(val);
                } else if (strcmp(key, "workspace_branch") == 0) {
                    copy_str(t->workspace_branch, sizeof(t->workspace_branch), val);
                } else if (strcmp(key, "handoff_reason") == 0) {
                    copy_str(t->handoff_reason, sizeof(t->handoff_reason), val);
                } else if (strcmp(key, "handoff_by") == 0) {
                    copy_str(t->handoff_by, sizeof(t->handoff_by), val);
                } else if (strcmp(key, "tags") == 0) {
                    ticket_add_tags_csv(t, val);
                }
            }
        }

        if (!nl) break;
        p = nl + 1;
    }

    if (!found_end || strcmp(t->id, id) != 0) return false;
    if (!full) return true;

    /* Skip leading blank lines after frontmatter */
    while (*p == '\r' || *p == '\n') p++;

    /* Find the final "## Log\n" section if present and valid */
    const char *log_hdr = NULL;
    const char *scan = p;
    while (*scan) {
        if ((scan == p || scan[-1] == '\n') && strncmp(scan, "## Log\n", 7) == 0) {
            if (is_valid_log_section(scan + 7)) {
                log_hdr = scan;
            }
        }
        const char *nl = strchr(scan, '\n');
        if (!nl) break;
        scan = nl + 1;
    }

    if (log_hdr) {
        size_t blen = (size_t)(log_hdr - p);
        while (blen > 0 && (p[blen - 1] == '\n' || p[blen - 1] == '\r')) blen--;
        if (blen > 0) sb_append_mem(&t->body, p, blen);
        sb_append(&t->log, log_hdr + 7);
    } else {
        size_t blen = strlen(p);
        while (blen > 0 && (p[blen - 1] == '\n' || p[blen - 1] == '\r')) blen--;
        if (blen > 0) sb_append_mem(&t->body, p, blen);
    }

    return true;
}

static bool load_ticket_file(const char *dir, const char *id, bool full, Ticket *t) {
    ticket_init(t);
    char path[MAX_PATH_BUF];
    struct stat st;
    if (!ticket_file_path(dir, id, path, sizeof(path)) ||
        lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    StrBuf content;
    sb_init(&content);
    if (!read_entire_file(path, &content)) {
        sb_free(&content);
        return false;
    }
    bool ok = parse_ticket_content(content.data, id, full, t);
    sb_free(&content);
    return ok;
}

static bool save_ticket_file(const char *dir, const Ticket *t) {
    char path[MAX_PATH_BUF];
    if (!ticket_file_path(dir, t->id, path, sizeof(path))) return false;
    StrBuf out;
    sb_init(&out);
    serialize_ticket(t, &out);
    bool ok = write_file_atomic(path, out.data ? out.data : "", out.len);
    sb_free(&out);
    return ok;
}

/* Load all tickets in dir. Caller must free each ticket and the array. */
static bool load_all_tickets(const char *dir, bool full, Ticket **out_list, size_t *out_count) {
    *out_list  = NULL;
    *out_count = 0;

    DIR *d = opendir(dir);
    if (!d) return false;

    size_t cap = 16;
    Ticket *list = malloc(cap * sizeof(Ticket));
    if (!list) {
        closedir(d);
        return false;
    }
    size_t count = 0;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        size_t nlen = strlen(name);
        if (nlen <= 3 || strcmp(name + nlen - 3, ".md") != 0) continue;
        char id[65];
        if (nlen - 3 >= sizeof(id)) continue;
        memcpy(id, name, nlen - 3);
        id[nlen - 3] = '\0';
        if (!is_valid_id(id)) continue;

        Ticket t;
        if (!load_ticket_file(dir, id, full, &t)) {
            ticket_free(&t);
            continue;
        }
        if (count == cap) {
            cap *= 2;
            Ticket *nl = realloc(list, cap * sizeof(Ticket));
            if (!nl) {
                ticket_free(&t);
                for (size_t i = 0; i < count; i++) ticket_free(&list[i]);
                free(list);
                closedir(d);
                return false;
            }
            list = nl;
        }
        list[count++] = t;
    }
    closedir(d);

    *out_list  = list;
    *out_count = count;
    return true;
}

static const Ticket *ticket_by_id(const Ticket *list, size_t count, const char *id) {
    for (size_t i = 0; i < count; i++)
        if (!strcmp(list[i].id, id)) return &list[i];
    return NULL;
}

/* Queue scans already have the effective statuses; individual commands read only their predecessors. */
static void resolve_dependencies(const char *dir, Ticket *t, time_t now, const Ticket *list, size_t count) {
    char host[MAX_SMALL_LEN] = "";
    for (size_t i = 0; i < t->deps.count; i++) {
        Dependency *d = &t->deps.items[i];
        if (d->status) continue;
        d->status = "missing";
        if (list) {
            const Ticket *dep = ticket_by_id(list, count, d->id);
            if (dep) d->status = status_to_str(ticket_effective_status(dep));
        } else {
            Ticket dep;
            if (load_ticket_file(dir, d->id, false, &dep)) {
                if (!host[0]) get_local_host_id(host, sizeof(host));
                ticket_eval_lease(&dep, now, host);
                d->status = status_to_str(ticket_effective_status(&dep));
            }
            ticket_free(&dep);
        }
    }
}

/* Validate the proposed edges under the write lock; visit each reachable ticket once. */
static bool validate_dependencies(const char *dir, const Ticket *t, char *error, size_t size) {
    Dependencies queue = {0};
    const Dependencies *edges = &t->deps;
    Ticket dep;
    ticket_init(&dep);
    size_t next = 0;
    bool ok = false;
    for (;;) {
        for (size_t i = 0; i < edges->count; i++) {
            const char *id = edges->items[i].id;
            if (strcmp(id, t->id) == 0) {
                snprintf(error, size, "dependency cycle back to %s", id);
                goto finish;
            }
            if (!add_dependency(&queue, id, strlen(id))) {
                snprintf(error, size, "could not validate dependencies");
                goto finish;
            }
        }
        if (next == queue.count) { ok = true; break; }
        ticket_free(&dep);
        const char *id = queue.items[next++].id;
        if (!load_ticket_file(dir, id, false, &dep)) {
            snprintf(error, size, "dependency not found: %s", id);
            break;
        }
        edges = &dep.deps;
    }
finish:
    ticket_free(&dep);
    free(queue.items);
    return ok;
}

/* Highest priority first, then the oldest ticket, then the ID. */
static int compare_ticket_order(TicketPriority pa, time_t ca, const char *ia,
                                TicketPriority pb, time_t cb, const char *ib) {
    if (pa != pb) return (pb > pa) ? 1 : -1;
    if (ca != cb) return (ca < cb) ? -1 : 1;
    return strcmp(ia, ib);
}

static int compare_tickets_priority(const void *a, const void *b) {
    const Ticket *ta = (const Ticket *)a;
    const Ticket *tb = (const Ticket *)b;
    return compare_ticket_order(ta->priority, ta->created_at, ta->id, tb->priority, tb->created_at, tb->id);
}

static const char overview_marker[] = "<!-- Generated by agenticket. Do not edit. -->\n";
static const char overview_intro[] =
    "\n# Tickets\n\n"
    "Snapshot of the ticket list. Lease status is checked when this file is refreshed.\n\n";
static const char overview_table[] =
    "| Ticket | Status | Priority | Type | Title | Claim |\n"
    "| --- | --- | --- | --- | --- | --- |\n";
static const char overview_error[] =
    "could not refresh TICKETS.md; check that it is writable and generated by agenticket";

static const char *overview_heading(bool active) {
    return active ? "## Active tickets\n\n" : "## Closed tickets\n\n";
}

static const char *overview_empty(bool active) {
    return active ? "No active tickets.\n" : "No closed tickets.\n";
}

/* A store named .tickets keeps TICKETS.md beside it; any other store holds its own. */
static bool overview_is_standard(const char *dir) {
    size_t end = strlen(dir);
    while (end > 0 && dir[end - 1] == '/') end--;
    size_t base = end;
    while (base > 0 && dir[base - 1] != '/') base--;
    const size_t standard_len = sizeof(".tickets") - 1;
    return end - base == standard_len && memcmp(dir + base, ".tickets", standard_len) == 0;
}

static void append_overview_cell(StrBuf *out, const char *text) {
    for (const char *p = text; *p; p++) {
        if (strchr("\\|<>&`*_~[]!", *p)) {
            char entity[8];
            snprintf(entity, sizeof(entity), "&#%u;", (unsigned int)(unsigned char)*p);
            sb_append(out, entity);
        } else {
            sb_append_char(out, *p == '\r' ? ' ' : *p);
        }
    }
}

static void append_overview_row(StrBuf *out, const Ticket *t, const char *ticket_dir) {
    TicketStatus status = ticket_effective_status(t);
    sb_append(out, "| [");
    append_overview_cell(out, t->id);
    sb_append(out, "](");
    sb_append(out, ticket_dir);
    sb_append(out, t->id);
    sb_append(out, ".md) | ");
    sb_append(out, status_to_str(status));
    sb_append(out, " | ");
    sb_append(out, prio_to_str(t->priority));
    sb_append(out, " | ");
    append_overview_cell(out, t->type);
    sb_append(out, " | ");
    append_overview_cell(out, t->title);
    sb_append(out, " | ");
    if (t->lease_expired) {
        sb_append(out, "Expired (");
        sb_append(out, t->expired_reason);
        sb_append(out, "), previously ");
        append_overview_cell(out, t->claimed_by);
    } else if (status == STATUS_IN_PROGRESS) {
        char until[32];
        format_iso8601(t->lease_until, until, sizeof(until));
        append_overview_cell(out, t->claimed_by);
        sb_append(out, " until ");
        sb_append(out, until);
    }
    sb_append(out, " |\n");
}

static void append_overview_section(StrBuf *out, const Ticket *list, size_t count,
                                    const char *ticket_dir, bool active) {
    sb_append(out, overview_heading(active));
    bool empty = true;
    for (size_t i = 0; i < count; i++) {
        const Ticket *t = &list[i];
        if (status_is_active(ticket_effective_status(t)) != active) continue;
        if (empty) {
            sb_append(out, overview_table);
            empty = false;
        }
        append_overview_row(out, t, ticket_dir);
    }
    if (empty) sb_append(out, overview_empty(active));
}

static bool write_overview(const char *path, const StrBuf *out) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return errno == ENOENT && write_file_atomic(path, out->data, out->len);
    }
    if (!S_ISREG(st.st_mode)) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char buf[4096];
    size_t off = sizeof(overview_marker) - 1;
    bool generated = fread(buf, 1, off, f) == off && memcmp(buf, overview_marker, off) == 0;
    bool same = generated && (uintmax_t)st.st_size == out->len;
    while (same && off < out->len) {
        size_t len = out->len - off;
        if (len > sizeof(buf)) len = sizeof(buf);
        same = fread(buf, 1, len, f) == len && memcmp(buf, out->data + off, len) == 0;
        off += len;
    }
    bool readable = !ferror(f);
    fclose(f);
    return generated && readable && (same || write_file_atomic(path, out->data, out->len));
}

/* Call under the store lock so a concurrent writer cannot publish an older snapshot. */
static bool refresh_overview(const char *dir) {
    size_t base = strlen(dir);
    while (base > 0 && dir[base - 1] == '/') base--;
    while (base > 0 && dir[base - 1] != '/') base--;
    bool standard = overview_is_standard(dir);
    char path[MAX_PATH_BUF];
    int n = standard ? snprintf(path, sizeof(path), "%.*sTICKETS.md", (int)base, dir)
                     : snprintf(path, sizeof(path), "%s/TICKETS.md", dir);
    if (n < 0 || (size_t)n >= sizeof(path)) return false;

    Ticket *list;
    size_t count;
    if (!load_all_tickets(dir, false, &list, &count)) return false;
    time_t now = time(NULL);
    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));
    for (size_t i = 0; i < count; i++) ticket_eval_lease(&list[i], now, local_host);
    qsort(list, count, sizeof(Ticket), compare_tickets_priority);

    StrBuf out;
    sb_init(&out);
    sb_append(&out, overview_marker);
    sb_append(&out, overview_intro);
    const char *ticket_dir = standard ? ".tickets/" : "./";
    append_overview_section(&out, list, count, ticket_dir, true);
    sb_append_char(&out, '\n');
    append_overview_section(&out, list, count, ticket_dir, false);
    bool ok = write_overview(path, &out);
    sb_free(&out);
    for (size_t i = 0; i < count; i++) ticket_free(&list[i]);
    free(list);
    return ok;
}

static void refresh_overview_after_write(const char *dir) {
    /* The ticket already changed; keep returning its ID or claim token on success. */
    if (!refresh_overview(dir)) {
        fprintf(stderr, "agenticket: warning: %s, then run 'agenticket init'\n", overview_error);
    }
}

static bool save_ticket_and_refresh(const char *dir, const Ticket *t) {
    if (!save_ticket_file(dir, t)) return false;
    refresh_overview_after_write(dir);
    return true;
}

/* ============================================================================
 * Minimal Recursive-Descent JSON Input Parser (for `add --from-json`)
 * ============================================================================ */

typedef struct {
    const char *p;
} JsonParser;

static void jp_skip_ws(JsonParser *jp) {
    while (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\r' || *jp->p == '\n') {
        jp->p++;
    }
}

static void sb_append_utf8(StrBuf *sb, unsigned int cp) {
    if (cp <= 0x7F) {
        sb_append_char(sb, (char)cp);
    } else if (cp <= 0x7FF) {
        sb_append_char(sb, (char)(0xC0 | (cp >> 6)));
        sb_append_char(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        sb_append_char(sb, (char)(0xE0 | (cp >> 12)));
        sb_append_char(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_append_char(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        sb_append_char(sb, (char)(0xF0 | (cp >> 18)));
        sb_append_char(sb, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_append_char(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_append_char(sb, (char)(0x80 | (cp & 0x3F)));
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool jp_parse_hex4(JsonParser *jp, unsigned int *out) {
    unsigned int v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hex_val(jp->p[i]);
        if (h < 0) return false;
        v = (v << 4) | (unsigned int)h;
    }
    jp->p += 4;
    *out = v;
    return true;
}

static bool jp_parse_string(JsonParser *jp, StrBuf *out) {
    jp_skip_ws(jp);
    if (*jp->p != '"') return false;
    jp->p++;
    while (*jp->p) {
        char c = *jp->p++;
        if (c == '"') return true;
        if (c == '\\') {
            char esc = *jp->p++;
            switch (esc) {
                case '"':  sb_append_char(out, '"');  break;
                case '\\': sb_append_char(out, '\\'); break;
                case '/':  sb_append_char(out, '/');  break;
                case 'b':  sb_append_char(out, '\b'); break;
                case 'f':  sb_append_char(out, '\f'); break;
                case 'n':  sb_append_char(out, '\n'); break;
                case 'r':  sb_append_char(out, '\r'); break;
                case 't':  sb_append_char(out, '\t'); break;
                case 'u': {
                    unsigned int cp = 0;
                    if (!jp_parse_hex4(jp, &cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && jp->p[0] == '\\' && jp->p[1] == 'u') {
                        jp->p += 2;
                        unsigned int lo = 0;
                        if (!jp_parse_hex4(jp, &lo)) return false;
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                    }
                    sb_append_utf8(out, cp);
                    break;
                }
                default: return false;
            }
        } else if ((unsigned char)c < 0x20) {
            return false;
        } else {
            sb_append_char(out, c);
        }
    }
    return false;
}

static bool jp_skip_value(JsonParser *jp, int depth) {
    if (depth > 32) return false;
    jp_skip_ws(jp);
    char c = *jp->p;
    if (c == '"') {
        StrBuf tmp;
        sb_init(&tmp);
        bool ok = jp_parse_string(jp, &tmp);
        sb_free(&tmp);
        return ok;
    } else if (c == '{') {
        jp->p++;
        jp_skip_ws(jp);
        if (*jp->p == '}') { jp->p++; return true; }
        for (;;) {
            StrBuf k;
            sb_init(&k);
            bool ok = jp_parse_string(jp, &k);
            sb_free(&k);
            if (!ok) return false;
            jp_skip_ws(jp);
            if (*jp->p != ':') return false;
            jp->p++;
            if (!jp_skip_value(jp, depth + 1)) return false;
            jp_skip_ws(jp);
            if (*jp->p == ',') { jp->p++; continue; }
            if (*jp->p == '}') { jp->p++; return true; }
            return false;
        }
    } else if (c == '[') {
        jp->p++;
        jp_skip_ws(jp);
        if (*jp->p == ']') { jp->p++; return true; }
        for (;;) {
            if (!jp_skip_value(jp, depth + 1)) return false;
            jp_skip_ws(jp);
            if (*jp->p == ',') { jp->p++; continue; }
            if (*jp->p == ']') { jp->p++; return true; }
            return false;
        }
    } else if (strncmp(jp->p, "true", 4) == 0) {
        jp->p += 4;
        return true;
    } else if (strncmp(jp->p, "false", 5) == 0) {
        jp->p += 5;
        return true;
    } else if (strncmp(jp->p, "null", 4) == 0) {
        jp->p += 4;
        return true;
    } else if (c == '-' || isdigit((unsigned char)c)) {
        if (*jp->p == '-') jp->p++;
        if (!isdigit((unsigned char)*jp->p)) return false;
        while (isdigit((unsigned char)*jp->p)) jp->p++;
        if (*jp->p == '.') {
            jp->p++;
            if (!isdigit((unsigned char)*jp->p)) return false;
            while (isdigit((unsigned char)*jp->p)) jp->p++;
        }
        if (*jp->p == 'e' || *jp->p == 'E') {
            jp->p++;
            if (*jp->p == '+' || *jp->p == '-') jp->p++;
            if (!isdigit((unsigned char)*jp->p)) return false;
            while (isdigit((unsigned char)*jp->p)) jp->p++;
        }
        return true;
    }
    return false;
}

typedef struct {
    char           type[MAX_SMALL_LEN];
    bool           has_type;
    TicketPriority priority;
    bool           has_priority;
    StrBuf         title;  /* raw: rewritten and sanitized by the caller */
    bool           has_title;
    StrBuf         body;
    bool           has_body;
    char           by[MAX_SMALL_LEN];
    bool           has_by;
    char           model[MAX_SMALL_LEN];
    bool           has_dependencies;
    char           tags[MAX_TAGS][MAX_TAG_LEN];
    int            tag_count;
} AddJsonInput;

static bool parse_add_json(const char *src, AddJsonInput *in, Dependencies *deps) {
    memset(in, 0, sizeof(*in));
    sb_init(&in->title);
    sb_init(&in->body);

    JsonParser jp = { src };
    jp_skip_ws(&jp);
    if (*jp.p != '{') return false;
    jp.p++;
    jp_skip_ws(&jp);
    if (*jp.p == '}') { jp.p++; return true; }

    for (;;) {
        StrBuf key;
        sb_init(&key);
        if (!jp_parse_string(&jp, &key)) {
            sb_free(&key);
            return false;
        }
        jp_skip_ws(&jp);
        if (*jp.p != ':') {
            sb_free(&key);
            return false;
        }
        jp.p++;
        jp_skip_ws(&jp);

        const char *k = key.data ? key.data : "";
        bool is_deps = strcmp(k, "depends_on") == 0;
        if (is_deps && *jp.p != '[') { sb_free(&key); return false; }
        if (is_deps) in->has_dependencies = true;
        if ((is_deps || strcmp(k, "tags") == 0) && *jp.p == '[') {
            jp.p++;
            jp_skip_ws(&jp);
            if (*jp.p == ']') {
                jp.p++;
            } else {
                for (;;) {
                    StrBuf tv;
                    sb_init(&tv);
                    if (!jp_parse_string(&jp, &tv)) {
                        sb_free(&tv);
                        sb_free(&key);
                        return false;
                    }
                    if (is_deps) {
                        if (!tv.len || !add_dependency(deps, tv.data, tv.len)) {
                            sb_free(&tv);
                            sb_free(&key);
                            return false;
                        }
                    } else if (in->tag_count < MAX_TAGS && tv.data && tv.data[0]) {
                        sanitize_line(in->tags[in->tag_count++], MAX_TAG_LEN, tv.data);
                    }
                    sb_free(&tv);
                    jp_skip_ws(&jp);
                    if (*jp.p == ',') { jp.p++; continue; }
                    if (*jp.p == ']') { jp.p++; break; }
                    sb_free(&key);
                    return false;
                }
            }
        } else if ((strcmp(k, "title") == 0 || strcmp(k, "type") == 0 ||
                    strcmp(k, "priority") == 0 || strcmp(k, "body") == 0 ||
                    strcmp(k, "description") == 0 || strcmp(k, "by") == 0 ||
                    strcmp(k, "created_by") == 0 || strcmp(k, "model") == 0) && *jp.p == '"') {
            StrBuf val;
            sb_init(&val);
            if (!jp_parse_string(&jp, &val)) {
                sb_free(&val);
                sb_free(&key);
                return false;
            }
            const char *v = val.data ? val.data : "";
            if (strcmp(k, "title") == 0) {
                sb_free(&in->title);
                sb_init(&in->title);
                sb_append(&in->title, v);
                in->has_title = true;
            } else if (strcmp(k, "type") == 0) {
                sanitize_line(in->type, sizeof(in->type), v);
                in->has_type = true;
            } else if (strcmp(k, "priority") == 0) {
                if (!str_to_prio(v, &in->priority)) {
                    sb_free(&val);
                    sb_free(&key);
                    return false;
                }
                in->has_priority = true;
            } else if (strcmp(k, "body") == 0 || strcmp(k, "description") == 0) {
                sb_free(&in->body);
                sb_init(&in->body);
                sb_append(&in->body, v);
                in->has_body = true;
            } else if (strcmp(k, "by") == 0 || strcmp(k, "created_by") == 0) {
                sanitize_line(in->by, sizeof(in->by), v);
                in->has_by = true;
            } else if (strcmp(k, "model") == 0) {
                if (val.len >= sizeof(in->model)) {
                    sb_free(&val);
                    sb_free(&key);
                    return false;
                }
                sanitize_line(in->model, sizeof(in->model), v);
            }
            sb_free(&val);
        } else {
            if (!jp_skip_value(&jp, 0)) {
                sb_free(&key);
                return false;
            }
        }

        sb_free(&key);
        jp_skip_ws(&jp);
        if (*jp.p == ',') { jp.p++; continue; }
        if (*jp.p == '}') { jp.p++; break; }
        return false;
    }

    jp_skip_ws(&jp);
    return *jp.p == '\0';
}

/* ============================================================================
 * Output Formatting (JSON and Human-Readable Text)
 * ============================================================================ */

static void append_ticket_json(StrBuf *sb, Ticket *t, time_t now, bool full, const char *dir) {
    resolve_dependencies(dir, t, now, NULL, 0);
    char ts[32];
    char num[64];

    sb_append_char(sb, '{');
    sb_append(sb, "\"id\":");         sb_append_json_str(sb, t->id);
    sb_append(sb, ",\"type\":");      sb_append_json_str(sb, t->type);
    sb_append(sb, ",\"status\":");    sb_append_json_str(sb, status_to_str(ticket_effective_status(t)));
    sb_append(sb, ",\"stored_status\":"); sb_append_json_str(sb, status_to_str(t->status));
    sb_append(sb, ",\"available\":"); sb_append(sb, ticket_is_available(t) ? "true" : "false");
    sb_append(sb, ",\"depends_on\":[");
    for (size_t i = 0; i < t->deps.count; i++) {
        if (i) sb_append_char(sb, ',');
        sb_append_json_str(sb, t->deps.items[i].id);
    }
    sb_append_char(sb, ']');
    sb_append(sb, ",\"priority\":");  sb_append_json_str(sb, prio_to_str(t->priority));
    sb_append(sb, ",\"title\":");     sb_append_json_str(sb, t->title);

    format_iso8601(t->created_at, ts, sizeof(ts));
    sb_append(sb, ",\"created_at\":"); sb_append_json_str(sb, ts);
    format_iso8601(t->updated_at, ts, sizeof(ts));
    sb_append(sb, ",\"updated_at\":"); sb_append_json_str(sb, ts);

    sb_append(sb, ",\"created_by\":");
    if (t->created_by[0]) sb_append_json_str(sb, t->created_by);
    else sb_append(sb, "null");
    sb_append(sb, ",\"model\":");
    if (t->model[0]) sb_append_json_str(sb, t->model);
    else sb_append(sb, "null");

    sb_append(sb, ",\"workspace_branch\":");
    if (t->workspace_branch[0]) sb_append_json_str(sb, t->workspace_branch);
    else sb_append(sb, "null");

    sb_append(sb, ",\"claimed_by\":");
    if (t->claimed_by[0]) sb_append_json_str(sb, t->claimed_by);
    else sb_append(sb, "null");

    if (full || t->claim_token[0]) {
        sb_append(sb, ",\"claim_token\":");
        if (t->claim_token[0]) sb_append_json_str(sb, t->claim_token);
        else sb_append(sb, "null");
    }

    sb_append(sb, ",\"claimed_host\":");
    if (t->claimed_host[0]) sb_append_json_str(sb, t->claimed_host);
    else sb_append(sb, "null");

    sb_append(sb, ",\"claimed_pid\":");
    if (t->claimed_pid > 0) {
        snprintf(num, sizeof(num), "%ld", t->claimed_pid);
        sb_append(sb, num);
    } else {
        sb_append(sb, "null");
    }

    sb_append(sb, ",\"claimed_at\":");
    if (t->claimed_at > 0) {
        format_iso8601(t->claimed_at, ts, sizeof(ts));
        sb_append_json_str(sb, ts);
    } else {
        sb_append(sb, "null");
    }

    sb_append(sb, ",\"lease_until\":");
    if (t->lease_until > 0) {
        format_iso8601(t->lease_until, ts, sizeof(ts));
        sb_append_json_str(sb, ts);
    } else {
        sb_append(sb, "null");
    }

    sb_append(sb, ",\"lease_expired\":");
    sb_append(sb, t->lease_expired ? "true" : "false");

    sb_append(sb, ",\"expired_reason\":");
    if (t->expired_reason[0]) sb_append_json_str(sb, t->expired_reason);
    else sb_append(sb, "null");

    sb_append(sb, ",\"lease_remaining_sec\":");
    if (t->status == STATUS_IN_PROGRESS && !t->lease_expired && t->lease_until > now) {
        snprintf(num, sizeof(num), "%lld", (long long)(t->lease_until - now));
        sb_append(sb, num);
    } else {
        sb_append(sb, "0");
    }

    sb_append(sb, ",\"tags\":[");
    for (int i = 0; i < t->tag_count; i++) {
        if (i > 0) sb_append_char(sb, ',');
        sb_append_json_str(sb, t->tags[i]);
    }
    sb_append_char(sb, ']');

    if (full) {
        sb_append(sb, ",\"body\":");
        sb_append_json_str(sb, t->body.data ? t->body.data : "");
        sb_append(sb, ",\"log\":[");
        const char *p = t->log.data ? t->log.data : "";
        bool first = true;
        while (*p) {
            const char *nl = strchr(p, '\n');
            size_t len = nl ? (size_t)(nl - p) : strlen(p);
            if (len > 0 && p[len - 1] == '\r') len--;
            if (len > 0) {
                const char *line = p;
                if (len >= 2 && line[0] == '-' && line[1] == ' ') {
                    line += 2;
                    len -= 2;
                }
                StrBuf entry;
                sb_init(&entry);
                sb_append_mem(&entry, line, len);
                if (!first) sb_append_char(sb, ',');
                sb_append_json_str(sb, entry.data ? entry.data : "");
                sb_free(&entry);
                first = false;
            }
            if (!nl) break;
            p = nl + 1;
        }
        sb_append_char(sb, ']');
    }

    sb_append_char(sb, '}');
}

static void print_json_error(const char *msg) {
    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, "{\"ok\":false,\"error\":");
    sb_append_json_str(&sb, msg);
    sb_append(&sb, "}\n");
    fputs(sb.data, stderr);
    sb_free(&sb);
}

static void print_error(bool as_json, const char *msg) {
    if (as_json) {
        print_json_error(msg);
    } else {
        fprintf(stderr, "agenticket: %s\n", msg);
    }
}

static void print_ticket_row(const Ticket *t, time_t now) {
    const char *eff = status_to_str(ticket_effective_status(t));
    char extra[256];
    extra[0] = '\0';

    if (t->status == STATUS_IN_PROGRESS) {
        if (t->lease_expired) {
            snprintf(extra, sizeof(extra), " [EXPIRED:%s was:%s]",
                     t->expired_reason, t->claimed_by);
        } else {
            char rem[32];
            format_duration_short((int64_t)(t->lease_until - now), rem, sizeof(rem));
            snprintf(extra, sizeof(extra), " [@%s ttl:%s]", t->claimed_by, rem);
        }
    }

    printf("%-10s %-11s %-8s %-11s %s%s\n",
           t->id, eff, prio_to_str(t->priority), t->type, t->title, extra);
}

static void print_dependencies(const Ticket *t, bool as_json) {
    if (as_json) putchar('[');
    else if (!t->deps.count) puts("No dependencies.");
    for (size_t i = 0; i < t->deps.count; i++) {
        const Dependency *d = &t->deps.items[i];
        if (as_json)
            printf("%s{\"id\":\"%s\",\"status\":\"%s\"}", i ? "," : "", d->id, d->status);
        else
            printf("%s  %s\n", d->id, d->status);
    }
    if (as_json) puts("]");
}

static void print_blocked(const Ticket *t, bool as_json) {
    StrBuf msg;
    sb_init(&msg);
    sb_append(&msg, t->id);
    sb_append(&msg, " blocked; prerequisites must be done:");
    for (size_t i = 0; i < t->deps.count; i++) {
        const Dependency *d = &t->deps.items[i];
        if (strcmp(d->status, "done") == 0) continue;
        sb_append_char(&msg, ' ');
        sb_append(&msg, d->id);
        sb_append(&msg, " (");
        sb_append(&msg, d->status);
        sb_append_char(&msg, ')');
    }
    print_error(as_json, msg.data);
    sb_free(&msg);
}

static void print_ticket_full(const Ticket *t, time_t now) {
    char ts[32];
    printf("ID:       %s\n", t->id);
    printf("Title:    %s\n", t->title);
    printf("Type:     %s\n", t->type);
    printf("Priority: %s\n", prio_to_str(t->priority));
    if (t->lease_expired) {
        printf("Status:   open (stored: in_progress, EXPIRED: %s)\n", t->expired_reason);
    } else {
        printf("Status:   %s\n", status_to_str(t->status));
    }
    format_iso8601(t->created_at, ts, sizeof(ts));
    printf("Created:  %s", ts);
    if (t->created_by[0]) printf(" by %s", t->created_by);
    printf("\n");
    if (t->model[0]) printf("Model:    %s\n", t->model);
    format_iso8601(t->updated_at, ts, sizeof(ts));
    printf("Updated:  %s\n", ts);

    if (t->claimed_by[0]) {
        format_iso8601(t->lease_until, ts, sizeof(ts));
        printf("Claimed:  %s", t->claimed_by);
        if (t->claimed_pid > 0) printf(" (pid=%ld@%s)", t->claimed_pid, t->claimed_host);
        if (t->lease_expired) {
            printf(" [EXPIRED at %s]\n", ts);
        } else {
            char rem[32];
            format_duration_short((int64_t)(t->lease_until - now), rem, sizeof(rem));
            printf(" until %s (%s left)\n", ts, rem);
        }
        if (t->claim_token[0]) {
            printf("Token:    %s\n", t->claim_token);
        }
    }

    if (t->tag_count > 0) {
        printf("Tags:     ");
        for (int i = 0; i < t->tag_count; i++) {
            if (i > 0) printf(", ");
            printf("%s", t->tags[i]);
        }
        printf("\n");
    }

    if (t->body.len > 0) {
        printf("\n%s\n", t->body.data);
    }
    if (t->log.len > 0) {
        printf("\nLog:\n%s", t->log.data);
    }
}

/* ============================================================================
 * Commands
 * ============================================================================ */

static void print_usage(void) {
    printf(
        "agenticket %s - local, git-friendly ticket CLI for AI agents\n\n"
        "Usage:\n"
        "  agenticket [--dir DIR] <command> [options]\n\n"
        "Commands:\n"
        "  init                           Initialize the project's .tickets/ directory\n"
        "  add        [options]           Create a new ticket\n"
        "  list       [options]           List tickets (default: open & in_progress)\n"
        "  show       <id> [--json]       Show full ticket details\n"
        "  claim      [<id> | --next]     Atomically claim a ticket with TTL lease\n"
        "  sync       [--base-only]       Fetch upstream and safely fast-forward the checkout\n"
        "  swarm      N [options]         Run up to N ticket workers in parallel\n"
        "  swarm      --explain [--test [--isolated]]  Show local work, owners and blockers\n"
        "  workspace  <id> --token TOKEN  Register the current linked worktree branch\n"
        "  deps       <id> [--json]       List direct prerequisites and their statuses\n"
        "  heartbeat  <id> [options]      Extend lease TTL on a claimed ticket (alias: renew)\n"
        "  release    <id> [options]      Return a claimed ticket back to open\n"
        "  done       <id> [options]      Mark a ticket done (alias: close)\n"
        "  cancel     <id> [options]      Mark a ticket cancelled\n"
        "  reopen     <id> [options]      Reopen a done/cancelled ticket\n"
        "  update     <id> [options]      Update title, type, priority, body, or tags\n"
        "  comment    <id> <msg>          Append a note to the ticket log\n"
        "  reap       [--dry-run]         Reset expired/dead-PID leases to open on disk\n"
        "  stats      [--json]            Show counts by status and type\n"
        "  publish    <id>[,<id>...]      Commit ticket records onto the upstream branch\n"
        "  push       <remote> <branch>   Push fast-forward to every push URL under one lock\n"
        "  version                        Show version\n\n"
        "Common options:\n"
        "  --dir DIR                      Override .tickets directory (or AGENTICKET_DIR)\n"
        "  --json                         Machine-readable JSON output\n"
        "  --by ACTOR                     Actor/agent name (or AGENTICKET_AGENT; default: agent)\n"
        "  --ttl DURATION                 Lease TTL: e.g. 15m, 1h, 90s, 2h30m (default: 30m)\n"
        "  --pid PID                      Optional local PID for instant crash detection\n"
        "  --token TOKEN                  Required to change or renew a claim unless forced\n",
        AGENTICKET_VERSION);
}

static int cmd_init(const char *opt_dir, int argc, char **argv) {
    bool as_json = false;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) as_json = true;
        else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) opt_dir = argv[++i];
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket init [--dir DIR] [--json]\n");
            return 0;
        }
    }

    char dir[MAX_PATH_BUF];
    bool existed;
    if (!resolve_tickets_dir(opt_dir, true, dir, sizeof(dir), &existed)) {
        print_error(as_json, "could not resolve tickets directory");
        return 1;
    }

    if (!init_tickets_dir(dir)) {
        print_error(as_json, "failed to initialize tickets directory");
        return 1;
    }

    int lock_fd = acquire_lock(dir);
    if (lock_fd < 0) {
        print_error(as_json, "failed to acquire lock");
        return 1;
    }
    bool refreshed = refresh_overview(dir);
    release_lock(lock_fd);
    if (!refreshed) {
        print_error(as_json, overview_error);
        return 1;
    }

    if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        sb_append(&sb, "{\"ok\":true,\"dir\":");
        sb_append_json_str(&sb, dir);
        sb_append(&sb, "}\n");
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        printf("Initialized %s\n", dir);
    }
    return 0;
}

static int cmd_add(const char *opt_dir, int argc, char **argv) {
    const char *type_arg  = NULL;
    const char *prio_arg  = NULL;
    const char *title_arg = NULL;
    const char *body_arg  = NULL;
    const char *by_arg    = NULL;
    const char *model_arg = NULL;
    const char *json_arg  = NULL;
    bool from_json        = false;
    const char *deps_arg = NULL;
    bool as_json          = false;
    const char *tags_arg[MAX_TAGS];
    int tag_arg_count = 0;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket add --title TITLE [--type bug|improvement|idea|task|test]\n"
                   "                      [--priority low|medium|high|critical] [--body TEXT|-]\n"
                   "                      --depends-on ID[,ID...] (use --depends-on '' for none)\n"
                   "                      [--tag TAG]... [--by ACTOR] [--model MODEL] [--from-json] [--json]\n");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if ((strcmp(argv[i], "--type") == 0 || strcmp(argv[i], "-t") == 0) && i + 1 < argc) {
            type_arg = argv[++i];
        } else if ((strcmp(argv[i], "--priority") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc) {
            prio_arg = argv[++i];
        } else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
            title_arg = argv[++i];
        } else if ((strcmp(argv[i], "--body") == 0 || strcmp(argv[i], "-b") == 0) && i + 1 < argc) {
            body_arg = argv[++i];
        } else if (strcmp(argv[i], "--depends-on") == 0 && !deps_arg && i + 1 < argc) {
            deps_arg = argv[++i];
        } else if (strcmp(argv[i], "--by") == 0 && i + 1 < argc) {
            by_arg = argv[++i];
        } else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
            model_arg = argv[++i];
        } else if (strcmp(argv[i], "--tag") == 0 && i + 1 < argc) {
            if (tag_arg_count < MAX_TAGS) tags_arg[tag_arg_count++] = argv[++i];
            else i++;
        } else if (strcmp(argv[i], "--tags") == 0 && i + 1 < argc) {
            if (tag_arg_count < MAX_TAGS) tags_arg[tag_arg_count++] = argv[++i];
            else i++;
        } else if (strcmp(argv[i], "--from-json") == 0) {
            from_json = true;
            if (i + 1 < argc && argv[i + 1][0] == '{') {
                json_arg = argv[++i];
            }
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
            if (i + 1 < argc && argv[i + 1][0] == '{') {
                from_json = true;
                json_arg = argv[++i];
            }
        } else if (argv[i][0] != '-' && !title_arg) {
            title_arg = argv[i];
        } else {
            char err[256];
            snprintf(err, sizeof(err), "unknown option: %s", argv[i]);
            print_error(as_json, err);
            return 1;
        }
    }

    /* Ergonomics: if --json passed without --title and stdin is piped, read JSON from stdin. */
    if (!from_json && as_json && !title_arg && !isatty(STDIN_FILENO)) {
        from_json = true;
    }

    Ticket t;
    if (model_arg && strlen(model_arg) >= sizeof(t.model)) {
        print_error(as_json, "model ID too long");
        return 1;
    }
    ticket_init(&t);
    /* Raw title; paths are rewritten once the store (and so ROOT) is known. */
    StrBuf title_raw;
    sb_init(&title_raw);

    bool declared_deps = deps_arg != NULL;
    if (from_json) {
        StrBuf raw;
        sb_init(&raw);
        if (json_arg) {
            sb_append(&raw, json_arg);
        } else if (!read_stdin_all(&raw)) {
            sb_free(&raw);
            sb_free(&title_raw);
            ticket_free(&t);
            print_error(as_json, "failed to read JSON from stdin");
            return 1;
        }
        AddJsonInput jin;
        if (!parse_add_json(raw.data ? raw.data : "", &jin, &t.deps)) {
            sb_free(&jin.title);
            sb_free(&jin.body);
            sb_free(&raw);
            sb_free(&title_raw);
            ticket_free(&t);
            print_error(as_json, "invalid JSON input");
            return 1;
        }
        sb_free(&raw);
        declared_deps = declared_deps || jin.has_dependencies;

        if (jin.has_type && jin.type[0]) copy_str(t.type, sizeof(t.type), jin.type);
        if (jin.has_priority) t.priority = jin.priority;
        if (jin.has_title && jin.title.data) sb_append(&title_raw, jin.title.data);
        if (jin.has_body && jin.body.data) sb_append(&t.body, jin.body.data);
        if (jin.has_by) copy_str(t.created_by, sizeof(t.created_by), jin.by);
        copy_str(t.model, sizeof(t.model), jin.model);
        for (int i = 0; i < jin.tag_count; i++) ticket_add_tag(&t, jin.tags[i]);
        sb_free(&jin.title);
        sb_free(&jin.body);
    }

    if (!declared_deps) {
        sb_free(&title_raw);
        ticket_free(&t);
        print_error(as_json, "Missing dependencies. Use --depends-on ID[,ID...] or --depends-on '' for none (JSON: depends_on array, [] for none).");
        return 1;
    }
    if (deps_arg && !parse_dependencies(&t.deps, deps_arg, strlen(deps_arg))) {
        sb_free(&title_raw);
        ticket_free(&t);
        print_error(as_json, "invalid --depends-on (expected comma-separated ticket IDs)");
        return 1;
    }

    if (type_arg) sanitize_line(t.type, sizeof(t.type), type_arg);
    for (char *p = t.type; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (!is_valid_slug(t.type)) {
        sb_free(&title_raw);
        ticket_free(&t);
        print_error(as_json, "invalid --type (use lowercase letters, digits, '-' or '_')");
        return 1;
    }

    if (prio_arg) {
        if (!str_to_prio(prio_arg, &t.priority)) {
            sb_free(&title_raw);
            ticket_free(&t);
            print_error(as_json, "invalid --priority (use low, medium, high, critical)");
            return 1;
        }
    }

    if (title_arg) {
        sb_free(&title_raw);
        sb_init(&title_raw);
        sb_append(&title_raw, title_arg);
    }
    sanitize_line(t.title, sizeof(t.title), title_raw.data);
    if (!t.title[0]) {
        sb_free(&title_raw);
        ticket_free(&t);
        print_error(as_json, "missing required --title");
        return 1;
    }

    if (body_arg) {
        sb_free(&t.body);
        sb_init(&t.body);
        if (strcmp(body_arg, "-") == 0) {
            if (!read_stdin_all(&t.body)) {
                sb_free(&title_raw);
                ticket_free(&t);
                print_error(as_json, "failed to read body from stdin");
                return 1;
            }
        } else {
            sb_append(&t.body, body_arg);
        }
    }

    for (int i = 0; i < tag_arg_count; i++) {
        ticket_add_tags_csv(&t, tags_arg[i]);
    }

    if (by_arg) {
        sanitize_line(t.created_by, sizeof(t.created_by), by_arg);
    } else if (!t.created_by[0]) {
        get_default_actor(t.created_by, sizeof(t.created_by));
    }
    if (model_arg) sanitize_line(t.model, sizeof(t.model), model_arg);

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed)) {
        sb_free(&title_raw);
        ticket_free(&t);
        print_error(as_json, "could not resolve tickets directory");
        return 1;
    }
    if (!existed && !init_tickets_dir(dir)) {
        sb_free(&title_raw);
        ticket_free(&t);
        print_error(as_json, "failed to create tickets directory");
        return 1;
    }

    PathRewriter rw;
    path_rewriter_init(&rw, dir);
    rewrite_line(&rw, t.title, sizeof(t.title), title_raw.data);
    sb_free(&title_raw);
    rewrite_local_paths_sb(&rw, &t.body);

    int lock_fd = acquire_lock(dir);
    if (lock_fd < 0) {
        ticket_free(&t);
        print_error(as_json, "failed to acquire lock");
        return 1;
    }

    /* Generate unique collision-free ID */
    bool got_id = false;
    for (int attempt = 0; attempt < 32; attempt++) {
        char hex[9];
        random_hex(hex, 6);
        snprintf(t.id, sizeof(t.id), "tk-%s", hex);
        char path[MAX_PATH_BUF];
        if (!ticket_file_path(dir, t.id, path, sizeof(path))) break;
        if (!path_exists(path)) {
            got_id = true;
            break;
        }
    }
    if (!got_id) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, "failed to generate unique ticket id");
        return 1;
    }

    char error[256];
    if (t.deps.count && !validate_dependencies(dir, &t, error, sizeof(error))) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, error);
        return 1;
    }
    time_t now = time(NULL);
    t.created_at = now;
    t.updated_at = now;
    t.status     = STATUS_OPEN;
    if (t.deps.count) ticket_log_dependencies(&t, now, t.created_by, "created with depends_on");
    else ticket_append_log(&t, now, t.created_by, "created");

    bool saved = save_ticket_and_refresh(dir, &t);
    release_lock(lock_fd);

    if (!saved) {
        ticket_free(&t);
        print_error(as_json, "failed to save ticket file");
        return 1;
    }

    if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        append_ticket_json(&sb, &t, now, true, dir);
        sb_append_char(&sb, '\n');
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        printf("%s\n", t.id);
    }

    ticket_free(&t);
    return 0;
}

static int cmd_list(const char *opt_dir, int argc, char **argv) {
    const char *filter_type       = NULL;
    const char *filter_tag        = NULL;
    const char *filter_claimed_by = NULL;
    bool has_status_filter        = false;
    TicketStatus filter_status    = STATUS_OPEN;
    bool has_prio_filter          = false;
    TicketPriority filter_prio    = PRIO_MEDIUM;
    bool only_available           = false;
    bool only_expired             = false;
    bool show_all                 = false;
    bool as_json                  = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket list [--type TYPE] [--status open|in_progress|done|cancelled]\n"
                   "                       [--available] [--expired] [--priority PRIO]\n"
                   "                       [--tag TAG] [--claimed-by ACTOR] [--all] [--json]\n"
                   "Ready tests: --available --type test for ordinary tests, add --tag isolated for dedicated runners.\n");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if ((strcmp(argv[i], "--type") == 0 || strcmp(argv[i], "-t") == 0) && i + 1 < argc) {
            filter_type = argv[++i];
        } else if ((strcmp(argv[i], "--status") == 0 || strcmp(argv[i], "-s") == 0) && i + 1 < argc) {
            if (!str_to_status(argv[++i], &filter_status)) {
                print_error(as_json, "invalid --status");
                return 1;
            }
            has_status_filter = true;
        } else if ((strcmp(argv[i], "--priority") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc) {
            if (!str_to_prio(argv[++i], &filter_prio)) {
                print_error(as_json, "invalid --priority");
                return 1;
            }
            has_prio_filter = true;
        } else if (strcmp(argv[i], "--tag") == 0 && i + 1 < argc) {
            filter_tag = argv[++i];
        } else if (strcmp(argv[i], "--claimed-by") == 0 && i + 1 < argc) {
            filter_claimed_by = argv[++i];
        } else if (strcmp(argv[i], "--available") == 0) {
            only_available = true;
        } else if (strcmp(argv[i], "--expired") == 0) {
            only_expired = true;
        } else if (strcmp(argv[i], "--all") == 0 || strcmp(argv[i], "-a") == 0) {
            show_all = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        } else {
            char err[256];
            snprintf(err, sizeof(err), "unknown option: %s", argv[i]);
            print_error(as_json, err);
            return 1;
        }
    }

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed)) {
        print_error(as_json, "could not resolve tickets directory");
        return 1;
    }
    if (!existed) {
        if (as_json) printf("[]\n");
        else if (isatty(STDOUT_FILENO)) puts("0 tickets");
        return 0;
    }

    Ticket *list = NULL;
    size_t count = 0;
    if (!load_all_tickets(dir, false, &list, &count)) {
        print_error(as_json, "failed to read tickets directory");
        return 1;
    }

    time_t now = time(NULL);
    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));

    for (size_t i = 0; i < count; i++) {
        ticket_eval_lease(&list[i], now, local_host);
    }
    qsort(list, count, sizeof(Ticket), compare_tickets_priority);

    StrBuf out;
    sb_init(&out);
    if (as_json) sb_append_char(&out, '[');
    size_t shown = 0;

    for (size_t i = 0; i < count; i++) {
        Ticket *t = &list[i];
        TicketStatus eff = ticket_effective_status(t);

        if (only_expired && !t->lease_expired) continue;
        if (has_status_filter && eff != filter_status) continue;
        if (!has_status_filter && !only_available && !only_expired && !show_all &&
            !status_is_active(eff)) continue;
        if (filter_type && strcmp(t->type, filter_type) != 0) continue;
        if (has_prio_filter && t->priority != filter_prio) continue;
        if (filter_tag && !ticket_has_tag(t, filter_tag)) continue;
        if (filter_claimed_by && strcmp(t->claimed_by, filter_claimed_by) != 0) continue;
        if (only_available || as_json) resolve_dependencies(dir, t, now, list, count);
        if (only_available && (!ticket_is_available(t) ||
                               ticket_queue(t) != manual_queue(filter_type, filter_tag))) continue;

        if (as_json) {
            if (shown) sb_append_char(&out, ',');
            append_ticket_json(&out, t, now, false, dir);
        } else {
            print_ticket_row(t, now);
        }
        shown++;
    }

    if (as_json) {
        sb_append(&out, "]\n");
        fputs(out.data, stdout);
    } else if (isatty(STDOUT_FILENO)) {
        printf("%zu ticket%s\n", shown, shown == 1 ? "" : "s");
    }
    sb_free(&out);

    for (size_t i = 0; i < count; i++) ticket_free(&list[i]);
    free(list);
    return 0;
}

static int cmd_show(const char *opt_dir, int argc, char **argv, bool deps_only) {
    const char *id = NULL;
    bool as_json = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket %s <id> [--json]\n", deps_only ? "deps" : "show");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        } else if (argv[i][0] != '-' && !id) {
            id = argv[i];
        } else {
            print_error(as_json, "unexpected argument");
            return 1;
        }
    }

    if (!id || !is_valid_id(id)) {
        print_error(as_json, "missing or invalid ticket id");
        return 1;
    }

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed) || !existed) {
        print_error(as_json, "no .tickets directory found");
        return 1;
    }

    Ticket t;
    if (!load_ticket_file(dir, id, !deps_only, &t)) {
        ticket_free(&t);
        print_error(as_json, "ticket not found");
        return 1;
    }

    time_t now = time(NULL);
    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));
    ticket_eval_lease(&t, now, local_host);

    resolve_dependencies(dir, &t, now, NULL, 0);
    if (deps_only) {
        print_dependencies(&t, as_json);
    } else if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        append_ticket_json(&sb, &t, now, true, dir);
        sb_append_char(&sb, '\n');
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        print_ticket_full(&t, now);
        if (t.deps.count) {
            puts("Dependencies:");
            print_dependencies(&t, false);
        }
    }

    ticket_free(&t);
    return 0;
}

static int cmd_claim(const char *opt_dir, int argc, char **argv, Ticket *claimed, WorkerQueue queue) {
    const char *id          = NULL;
    bool pick_next          = false;
    const char *by_arg      = NULL;
    const char *ttl_arg     = NULL;
    const char *filter_type = NULL;
    const char *filter_tag  = NULL;
    bool has_prio_filter    = false;
    TicketPriority filter_prio = PRIO_MEDIUM;
    long pid_arg            = 0;
    long capacity = 0;
    bool force              = false;
    bool as_json            = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket claim [<id> | --next] [--by ACTOR] [--ttl 30m] [--pid PID]\n"
                   "                        [--type TYPE] [--priority PRIO] [--tag TAG]\n"
                   "                        [--max-in-progress N] [--force] [--json]\n"
                   "Default --next skips tests. Use --next --type test for ordinary tests, "
                   "add --tag isolated for dedicated runners.\n");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if (strcmp(argv[i], "--next") == 0) {
            pick_next = true;
        } else if (strcmp(argv[i], "--by") == 0 && i + 1 < argc) {
            by_arg = argv[++i];
        } else if (strcmp(argv[i], "--ttl") == 0 && i + 1 < argc) {
            ttl_arg = argv[++i];
        } else if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            pid_arg = strtol(argv[++i], NULL, 10);
        } else if ((strcmp(argv[i], "--type") == 0 || strcmp(argv[i], "-t") == 0) && i + 1 < argc) {
            filter_type = argv[++i];
        } else if ((strcmp(argv[i], "--priority") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc) {
            if (!str_to_prio(argv[++i], &filter_prio)) {
                print_error(as_json, "invalid --priority");
                return 1;
            }
            has_prio_filter = true;
        } else if (strcmp(argv[i], "--tag") == 0 && i + 1 < argc) {
            filter_tag = argv[++i];
        } else if (strcmp(argv[i], "--max-in-progress") == 0 && i + 1 < argc) {
            char *end;
            errno = 0;
            capacity = strtol(argv[++i], &end, 10);
            if (errno || *end || capacity < 1) {
                print_error(as_json, "--max-in-progress requires a positive integer");
                return 1;
            }
        } else if (strcmp(argv[i], "--force") == 0) {
            force = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        } else if (argv[i][0] != '-' && !id) {
            id = argv[i];
        } else {
            char err[256];
            snprintf(err, sizeof(err), "unknown option: %s", argv[i]);
            print_error(as_json, err);
            return 1;
        }
    }

    if (!id && !pick_next) {
        print_error(as_json, "specify a ticket <id> or --next");
        return 1;
    }
    if (id && !is_valid_id(id)) {
        print_error(as_json, "invalid ticket id");
        return 1;
    }

    int64_t ttl_sec = DEFAULT_TTL_SEC;
    if (ttl_arg) {
        if (!parse_duration(ttl_arg, &ttl_sec)) {
            print_error(as_json, "invalid --ttl duration (e.g. 30m, 1h, 90s)");
            return 1;
        }
    }

    char actor[MAX_SMALL_LEN];
    if (by_arg) sanitize_line(actor, sizeof(actor), by_arg);
    else get_default_actor(actor, sizeof(actor));

    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed) || !existed) {
        print_error(as_json, "no .tickets directory found");
        return 1;
    }

    int lock_fd = acquire_lock(dir);
    if (lock_fd < 0) {
        print_error(as_json, "failed to acquire lock");
        return 1;
    }

    time_t now = time(NULL);
    /* Count leases under the same lock that publishes the claim. */
    if (capacity) {
        Ticket *list;
        size_t count;
        if (!load_all_tickets(dir, false, &list, &count)) {
            release_lock(lock_fd);
            print_error(as_json, "failed to read tickets");
            return 1;
        }
        long busy = 0;
        for (size_t i = 0; i < count; i++) {
            ticket_eval_lease(&list[i], now, local_host);
            if (ticket_effective_status(&list[i]) == STATUS_IN_PROGRESS) busy++;
            ticket_free(&list[i]);
        }
        free(list);
        if (busy >= capacity) {
            release_lock(lock_fd);
            print_error(as_json, "in-progress limit reached");
            return 2;
        }
    }

    Ticket chosen;
    ticket_init(&chosen);
    bool found = false;

    if (pick_next) {
        queue = manual_queue(filter_type, filter_tag);
        Ticket *list = NULL;
        size_t count = 0;
        if (!load_all_tickets(dir, true, &list, &count)) {
            release_lock(lock_fd);
            ticket_free(&chosen);
            print_error(as_json, "failed to read tickets");
            return 1;
        }
        for (size_t i = 0; i < count; i++) {
            ticket_eval_lease(&list[i], now, local_host);
        }
        qsort(list, count, sizeof(Ticket), compare_tickets_priority);

        const Ticket *first_blocked = NULL;
        for (size_t i = 0; i < count; i++) {
            Ticket *t = &list[i];
            if (ticket_effective_status(t) != STATUS_OPEN) continue;
            if (filter_type && strcmp(t->type, filter_type) != 0) continue;
            if (ticket_queue(t) != queue) continue;
            if (has_prio_filter && t->priority != filter_prio) continue;
            if (filter_tag && !ticket_has_tag(t, filter_tag)) continue;
            resolve_dependencies(dir, t, now, list, count);
            if (!ticket_is_available(t)) {
                if (!first_blocked) first_blocked = t;
                continue;
            }

            ticket_free(&chosen);
            chosen = *t;
            /* Transfer ownership out of list[i] */
            sb_init(&t->body);
            sb_init(&t->log);
            t->deps = (Dependencies){0};
            found = true;
            break;
        }
        if (!found) {
            if (first_blocked) print_blocked(first_blocked, as_json);
            else print_error(as_json, "no available tickets");
        }
        for (size_t i = 0; i < count; i++) ticket_free(&list[i]);
        free(list);

        if (!found) {
            release_lock(lock_fd);
            ticket_free(&chosen);
            return 2;
        }
    } else {
        if (!load_ticket_file(dir, id, true, &chosen)) {
            release_lock(lock_fd);
            ticket_free(&chosen);
            print_error(as_json, "ticket not found");
            return 1;
        }
        /* A ticket can be reclassified between the supervisor scan and
         * this locked read. Never give it to the wrong worker. */
        if (claimed && ticket_queue(&chosen) != queue) {
            release_lock(lock_fd);
            ticket_free(&chosen);
            return 2;
        }
        ticket_eval_lease(&chosen, now, local_host);
        resolve_dependencies(dir, &chosen, now, NULL, 0);
        if (!dependencies_done(&chosen)) {
            print_blocked(&chosen, as_json);
            release_lock(lock_fd);
            ticket_free(&chosen);
            return 1;
        }

        if (!force) {
            if (chosen.status == STATUS_DONE || chosen.status == STATUS_CANCELLED) {
                release_lock(lock_fd);
                ticket_free(&chosen);
                print_error(as_json, "ticket is already closed (use --force or reopen)");
                return 1;
            }
            if (chosen.status == STATUS_IN_PROGRESS && !chosen.lease_expired) {
                char msg[256];
                char ts[32];
                format_iso8601(chosen.lease_until, ts, sizeof(ts));
                snprintf(msg, sizeof(msg), "ticket already claimed by %s until %s (use --force to override)",
                         chosen.claimed_by, ts);
                release_lock(lock_fd);
                ticket_free(&chosen);
                print_error(as_json, msg);
                return 1;
            }
        }
    }

    /* Record reclaim note if previous claim expired or was overridden */
    if (chosen.status == STATUS_IN_PROGRESS) {
        ticket_record_handoff(&chosen, chosen.lease_expired ? chosen.expired_reason : "force");
    } else if (chosen.status != STATUS_OPEN) {
        chosen.handoff_reason[0] = '\0';
        chosen.handoff_by[0] = '\0';
        chosen.workspace_branch[0] = '\0';
    }
    if (chosen.status == STATUS_IN_PROGRESS && chosen.claimed_by[0]) {
        char note[256];
        if (chosen.lease_expired) {
            snprintf(note, sizeof(note), "reclaimed: previous claim by %s expired (%s)",
                     chosen.claimed_by, chosen.expired_reason);
        } else {
            snprintf(note, sizeof(note), "reclaimed: force-overrode active claim by %s",
                     chosen.claimed_by);
        }
        ticket_append_log(&chosen, now, actor, note);
    }

    chosen.status      = STATUS_IN_PROGRESS;
    chosen.updated_at  = now;
    chosen.claimed_at  = now;
    chosen.lease_until = now + (time_t)ttl_sec;
    copy_str(chosen.claimed_by, sizeof(chosen.claimed_by), actor);
    copy_str(chosen.claimed_host, sizeof(chosen.claimed_host), local_host);
    chosen.claimed_pid = pid_arg > 0 ? pid_arg : 0;
    random_hex(chosen.claim_token, 8);
    if (claimed) random_hex(chosen.assignment_id, 16);
    else chosen.assignment_id[0] = '\0';
    chosen.lease_expired = false;
    chosen.expired_reason[0] = '\0';

    char dur[32];
    format_duration_short(ttl_sec, dur, sizeof(dur));
    char logmsg[256];
    if (chosen.claimed_pid > 0) {
        snprintf(logmsg, sizeof(logmsg), "claimed (ttl=%s, pid=%ld)", dur, chosen.claimed_pid);
    } else {
        snprintf(logmsg, sizeof(logmsg), "claimed (ttl=%s)", dur);
    }
    ticket_append_log(&chosen, now, actor, logmsg);

    bool saved = save_ticket_and_refresh(dir, &chosen);
    release_lock(lock_fd);

    if (!saved) {
        ticket_free(&chosen);
        print_error(as_json, "failed to save ticket");
        return 1;
    }

    if (claimed) {
        *claimed = chosen; /* Transfer the exact lease acquired under the store lock. */
        return 0;
    }

    if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        append_ticket_json(&sb, &chosen, now, true, dir);
        sb.data[--sb.len] = '\0';
        sb_append(&sb, ",\"handoff\":");
        if (chosen.handoff_reason[0]) {
            StrBuf note;
            sb_init(&note);
            ticket_last_note(&chosen, &note);
            sb_append(&sb, "{\"reason\":"); sb_append_json_str(&sb, chosen.handoff_reason);
            sb_append(&sb, ",\"previous_by\":");
            if (chosen.handoff_by[0]) sb_append_json_str(&sb, chosen.handoff_by);
            else sb_append(&sb, "null");
            sb_append(&sb, ",\"branch\":");
            if (chosen.workspace_branch[0]) sb_append_json_str(&sb, chosen.workspace_branch);
            else sb_append(&sb, "null");
            sb_append(&sb, ",\"last_note\":");
            if (note.len) sb_append_json_str(&sb, note.data);
            else sb_append(&sb, "null");
            sb_append_char(&sb, '}');
            sb_free(&note);
        } else sb_append(&sb, "null");
        sb_append_char(&sb, '}');
        sb_append_char(&sb, '\n');
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        if (chosen.handoff_reason[0]) {
            StrBuf note;
            sb_init(&note);
            ticket_last_note(&chosen, &note);
            printf("HANDOFF: %s from %s; branch: %s\n%s%s\n\n",
                   chosen.handoff_reason, chosen.handoff_by[0] ? chosen.handoff_by : "unknown",
                   chosen.workspace_branch[0] ? chosen.workspace_branch : "none",
                   note.len ? "Last progress: " : "No progress note",
                   note.len ? note.data : "");
            sb_free(&note);
        }
        print_ticket_full(&chosen, now);
    }

    ticket_free(&chosen);
    return 0;
}

/* An actor name identifies a log entry, not a particular lease. */
static bool verify_claim_owner(const Ticket *t, const char *token, bool force,
                               char *err, size_t err_size) {
    if (force) return true;
    if (t->status == STATUS_IN_PROGRESS && t->lease_expired) {
        snprintf(err, err_size, "claim has expired; reclaim the ticket first");
        return false;
    }
    if (t->status == STATUS_IN_PROGRESS && (!token || !*token)) {
        snprintf(err, err_size, "active claim requires --token (use --force to override)");
        return false;
    }
    if (token && (t->status != STATUS_IN_PROGRESS || strcmp(t->claim_token, token) != 0)) {
        snprintf(err, err_size, "claim token mismatch");
        return false;
    }
    return true;
}

/* A fresh swarm assignment must not register an obsolete worktree even if
 * the harness defaults to local HEAD. Leave prior handoffs recoverable. */
static bool sw_run_base_check(const char *token, const char *branch, const Ticket *ticket);

static int cmd_workspace(const char *opt_dir, int argc, char **argv) {
    const char *id = NULL, *token = NULL;
    bool as_json = false;
    for (int i = 0; i < argc; i++)
        if (strcmp(argv[i], "--json") == 0) as_json = true;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket workspace <id> --token TOKEN [--json]\n");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            continue;
        } else if (argv[i][0] != '-' && !id) {
            id = argv[i];
        } else {
            print_error(as_json, "unknown or incomplete workspace option");
            return 1;
        }
    }
    if (!id || !is_valid_id(id) || !token || !*token) {
        print_error(as_json, "workspace requires a valid ticket id and --token");
        return 1;
    }
    char dir[MAX_PATH_BUF];
    bool existed = false;
    const char *selected = opt_dir && *opt_dir ? opt_dir : getenv("AGENTICKET_DIR");
    struct stat expected, actual;
    if (!discover_tickets_dir(false, dir, sizeof(dir), &existed) || !existed ||
        !linked_worktree_root[0] ||
        (selected && *selected && (stat(dir, &expected) || stat(selected, &actual) ||
         expected.st_dev != actual.st_dev || expected.st_ino != actual.st_ino))) {
        print_error(as_json, "workspace requires a linked worktree for this ticket store");
        return 1;
    }
    static const char prefix[] = "refs/heads/";
    char ref[sizeof(prefix) + MAX_FIELD_LEN];
    FILE *git = popen("git symbolic-ref --quiet HEAD", "r");
    if (!git) {
        print_error(as_json, "could not read current Git branch");
        return 1;
    }
    size_t n = fread(ref, 1, sizeof(ref), git);
    bool ok = !ferror(git);
    if (pclose(git) != 0 || !ok || n <= sizeof(prefix) || n >= sizeof(ref) ||
        ref[n - 1] != '\n' || memcmp(ref, prefix, sizeof(prefix) - 1) != 0) {
        print_error(as_json, "workspace requires a linked, non-detached worktree for this ticket store");
        return 1;
    }
    ref[n - 1] = '\0';
    const char *branch = ref + sizeof(prefix) - 1;
    int lock_fd = acquire_lock(dir);
    if (lock_fd < 0) {
        print_error(as_json, "failed to acquire lock");
        return 1;
    }
    Ticket t;
    if (!load_ticket_file(dir, id, true, &t)) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, "ticket not found");
        return 1;
    }
    time_t now = time(NULL);
    char host[MAX_SMALL_LEN], err[256];
    get_local_host_id(host, sizeof(host));
    ticket_eval_lease(&t, now, host);
    if (t.status != STATUS_IN_PROGRESS ||
        !verify_claim_owner(&t, token, false, err, sizeof(err))) {
        bool not_claimed = t.status != STATUS_IN_PROGRESS;
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, not_claimed ? "ticket is not in_progress" : err);
        return 1;
    }
    if (!sw_run_base_check(token, branch, &t)) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, "fresh workspace lacks the swarm base. Preserve edits and integrate AGENTICKET_BASE before registering");
        return 1;
    }
    copy_str(t.workspace_branch, sizeof(t.workspace_branch), branch);
    t.updated_at = now;
    bool saved = save_ticket_and_refresh(dir, &t);
    release_lock(lock_fd);
    if (!saved) {
        ticket_free(&t);
        print_error(as_json, "failed to save ticket");
        return 1;
    }
    if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        append_ticket_json(&sb, &t, now, true, dir);
        sb_append_char(&sb, '\n');
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        printf("%s workspace branch: %s\n", t.id, t.workspace_branch);
    }
    ticket_free(&t);
    return 0;
}

static int cmd_heartbeat(const char *opt_dir, int argc, char **argv) {
    const char *id        = NULL;
    const char *by_arg    = NULL;
    const char *token_arg = NULL;
    const char *ttl_arg   = NULL;
    bool force            = false;
    bool as_json          = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket heartbeat <id> [--by ACTOR] [--token TOKEN] [--ttl 30m] [--force] [--json]\n");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if (strcmp(argv[i], "--by") == 0 && i + 1 < argc) {
            by_arg = argv[++i];
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token_arg = argv[++i];
        } else if (strcmp(argv[i], "--ttl") == 0 && i + 1 < argc) {
            ttl_arg = argv[++i];
        } else if (strcmp(argv[i], "--force") == 0) {
            force = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        } else if (argv[i][0] != '-' && !id) {
            id = argv[i];
        }
    }

    if (!id || !is_valid_id(id)) {
        print_error(as_json, "missing or invalid ticket id");
        return 1;
    }

    int64_t ttl_sec = DEFAULT_TTL_SEC;
    if (ttl_arg && !parse_duration(ttl_arg, &ttl_sec)) {
        print_error(as_json, "invalid --ttl duration");
        return 1;
    }

    const char *actor_arg = by_arg ? by_arg : getenv("AGENTICKET_AGENT");

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed) || !existed) {
        print_error(as_json, "no .tickets directory found");
        return 1;
    }

    int lock_fd = acquire_lock(dir);
    if (lock_fd < 0) {
        print_error(as_json, "failed to acquire lock");
        return 1;
    }

    Ticket t;
    if (!load_ticket_file(dir, id, true, &t)) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, "ticket not found");
        return 1;
    }

    if (t.status != STATUS_IN_PROGRESS) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, "ticket is not in_progress");
        return 1;
    }
    time_t now = time(NULL);
    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));
    ticket_eval_lease(&t, now, local_host);

    char err[256];
    if (!verify_claim_owner(&t, token_arg, force, err, sizeof(err))) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, err);
        return 1;
    }

    t.updated_at  = now;
    t.lease_until = now + (time_t)ttl_sec;
    t.lease_expired = false;
    t.expired_reason[0] = '\0';

    char actor[MAX_SMALL_LEN];
    if (actor_arg && *actor_arg) sanitize_line(actor, sizeof(actor), actor_arg);
    else if (t.claimed_by[0]) copy_str(actor, sizeof(actor), t.claimed_by);
    else get_default_actor(actor, sizeof(actor));

    char dur[32];
    format_duration_short(ttl_sec, dur, sizeof(dur));
    char logmsg[128];
    snprintf(logmsg, sizeof(logmsg), "heartbeat (ttl=%s)", dur);
    ticket_append_log(&t, now, actor, logmsg);

    bool saved = save_ticket_and_refresh(dir, &t);
    release_lock(lock_fd);

    if (!saved) {
        ticket_free(&t);
        print_error(as_json, "failed to save ticket");
        return 1;
    }

    if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        append_ticket_json(&sb, &t, now, true, dir);
        sb_append_char(&sb, '\n');
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        char ts[32];
        format_iso8601(t.lease_until, ts, sizeof(ts));
        printf("%s lease extended until %s\n", t.id, ts);
    }

    ticket_free(&t);
    return 0;
}

typedef enum {
    TRANS_RELEASE = 0,
    TRANS_DONE,
    TRANS_CANCEL,
    TRANS_REOPEN
} TransitionKind;

/* Resolve against the shared store even from a sparse linked worktree. */
static bool project_marker(const char *dir, const char *name) {
    char marker[MAX_PATH_BUF];
    int n = snprintf(marker, sizeof(marker), "%s/../%s", dir, name);
    return n > 0 && (size_t)n < sizeof(marker) && path_exists(marker);
}

static bool completion_required(const char *dir) {
    return project_marker(dir, ".agenticket-require-completion");
}

static bool defer_tests(const char *dir) {
    return project_marker(dir, ".agenticket-defer-tests");
}

static bool has_text(const char *s) {
    return s && s[strspn(s, " \t\r\n\v\f")];
}

/* Caller holds the store lock. A handoff is pending work, never a pass. */
static bool linked_test(const char *dir, const char *id, const char *parent) {
    if (!id || !is_valid_id(id) || !strcmp(id, parent)) return false;
    Ticket test;
    bool linked = false;
    if (load_ticket_file(dir, id, true, &test) && test_ticket(&test) &&
        test.status == STATUS_OPEN && has_text(test.body.data)) {
        for (size_t i = 0; i < test.deps.count; i++)
            if (!strcmp(test.deps.items[i].id, parent)) linked = true;
    }
    ticket_free(&test);
    return linked;
}

/* Match top-level Markdown list numbers exactly. An unnumbered ticket
 * has one deliverable. This checks coverage, not the truth of the report. */
static bool check_implementation(const Ticket *t, const char *const *items, int count,
                                 char *err, size_t size) {
    bool used[MAX_EVIDENCE] = {false};
    for (int i = 0; i < count; i++) {
        size_t n = strspn(items[i], "0123456789");
        if (!n || items[i][n] != '=' || !has_text(items[i] + n + 1)) {
            snprintf(err, size, "use --implemented 'N=code and regression evidence' for each requirement");
            return false;
        }
        for (int j = 0; j < i; j++) {
            if (!strncmp(items[i], items[j], n + 1) ||
                !strcmp(items[i] + n + 1, strchr(items[j], '=') + 1)) {
                snprintf(err, size, "give distinct implementation evidence once per requirement");
                return false;
            }
        }
    }
    bool numbered = false;
    for (const char *p = t->body.data; p; ) {
        size_t n = strspn(p, "0123456789");
        if (n && (p[n] == '.' || p[n] == ')') && (p[n + 1] == ' ' || p[n + 1] == '\t')) {
            numbered = true;
            int i = 0;
            while (i < count && (strncmp(items[i], p, n) || items[i][n] != '=')) i++;
            if (i == count) {
                snprintf(err, size, "finish every requirement before closing. Missing --implemented "
                         "'%.*s=code and regression evidence' (use 1 for an unnumbered ticket)", (int)n, p);
                return false;
            }
            used[i] = true;
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
    if (!numbered) {
        if (count == 1 && !strncmp(items[0], "1=", 2)) return true;
        snprintf(err, size, "for an unnumbered ticket use --implemented '1=code and regression evidence for the entire scope'");
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (!used[i]) {
            snprintf(err, size, "unknown requirement in --implemented (use 1 for an unnumbered ticket)");
            return false;
        }
    }
    return true;
}

static int cmd_transition(const char *opt_dir, TransitionKind kind, int argc, char **argv) {
    const char *id        = NULL;
    const char *by_arg    = NULL;
    const char *token_arg = NULL;
    const char *note_arg  = NULL;
    const char *test_id = NULL;
    const char *items[MAX_EVIDENCE];
    int count = 0;
    bool blocked = false;
    bool force            = false;
    bool as_json          = false;

    const char *cmd_name = (kind == TRANS_RELEASE) ? "release" :
                           (kind == TRANS_DONE)    ? "done" :
                           (kind == TRANS_CANCEL)  ? "cancel" : "reopen";

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket %s <id> [--by ACTOR] [--token TOKEN] [--note TEXT]%s [--force] [--json]\n",
                   cmd_name, kind == TRANS_DONE ? " [--implemented N=EVIDENCE]... [--test-ticket ID]" :
                             kind == TRANS_RELEASE ? " [--blocked]" : "");
            if (kind == TRANS_DONE)
                puts("With .agenticket-require-completion, give distinct implementation and regression "
                     "evidence per numbered item (1 if unnumbered) and a note with revision and outcome.\n"
                     "With .agenticket-defer-tests, development work needs --test-ticket ID naming an open "
                     "--type test ticket with a plan and a dependency on this ticket.");
            if (kind == TRANS_RELEASE)
                puts("--blocked is a final handoff. Give the blocker, attempts and next action in --note. "
                     "Keep your claim during rate-limit waits.");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if (strcmp(argv[i], "--by") == 0 && i + 1 < argc) {
            by_arg = argv[++i];
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token_arg = argv[++i];
        } else if ((strcmp(argv[i], "--note") == 0 || strcmp(argv[i], "-m") == 0 ||
                    strcmp(argv[i], "--comment") == 0) && i + 1 < argc) {
            note_arg = argv[++i];
        } else if (!strcmp(argv[i], "--test-ticket")) {
            if (kind != TRANS_DONE || test_id || i + 1 == argc) {
                print_error(as_json, "expected done --test-ticket ID");
                return 1;
            }
            test_id = argv[++i];
        } else if (strcmp(argv[i], "--implemented") == 0) {
            if (kind != TRANS_DONE || i + 1 == argc || count == MAX_EVIDENCE) {
                print_error(as_json, "expected done --implemented N=EVIDENCE (up to 256 entries)");
                return 1;
            }
            items[count++] = argv[++i];
        } else if (strcmp(argv[i], "--blocked") == 0 && kind == TRANS_RELEASE) {
            blocked = true;
        } else if (strcmp(argv[i], "--force") == 0) {
            force = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        } else if (argv[i][0] != '-' && !id) {
            id = argv[i];
        }
    }

    if (!id || !is_valid_id(id)) {
        print_error(as_json, "missing or invalid ticket id");
        return 1;
    }

    const char *actor_arg = by_arg ? by_arg : getenv("AGENTICKET_AGENT");

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed) || !existed) {
        print_error(as_json, "no .tickets directory found");
        return 1;
    }

    int lock_fd = acquire_lock(dir);
    if (lock_fd < 0) {
        print_error(as_json, "failed to acquire lock");
        return 1;
    }

    Ticket t;
    if (!load_ticket_file(dir, id, true, &t)) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, "ticket not found");
        return 1;
    }

    time_t now = time(NULL);
    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));
    ticket_eval_lease(&t, now, local_host);

    char err[256];
    if (!verify_claim_owner(&t, token_arg, force, err, sizeof(err))) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, err);
        return 1;
    }
    if ((kind == TRANS_RELEASE && t.status != STATUS_IN_PROGRESS) ||
        (kind == TRANS_REOPEN && t.status != STATUS_DONE && t.status != STATUS_CANCELLED)) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, kind == TRANS_RELEASE ? "ticket is not in_progress" :
                                                   "ticket is not done or cancelled");
        return 1;
    }

    bool strict = completion_required(dir);
    bool handoff = kind == TRANS_DONE && !test_ticket(&t) && defer_tests(dir);
    err[0] = '\0';
    if (kind == TRANS_DONE && (strict || count)) {
        if (check_implementation(&t, items, count, err, sizeof(err)) && !has_text(note_arg))
            copy_str(err, sizeof(err), handoff ? "give --note with revision and pending checks" :
                     "give --note with revision, smoke action, observed result and deferred runs");
    } else if (kind == TRANS_RELEASE && (strict || blocked) && (!blocked || !has_text(note_arg))) {
        copy_str(err, sizeof(err), "keep working unless blocked. For a final handoff use release --blocked "
                 "--note 'concrete blocker, attempts and next action'. Keep the claim during rate limits");
    }
    if (!*err && (handoff || test_id)) {
        if (test_ticket(&t))
            copy_str(err, sizeof(err), "record the actual result on this test ticket");
        else if (!linked_test(dir, test_id, t.id))
            copy_str(err, sizeof(err), "give --test-ticket ID for an open --type test ticket with "
                     "a test plan in --body and --depends-on this ticket. Leave execution to swarm --test");
    }
    if (!*err && kind == TRANS_DONE && test_ticket(&t)) {
        resolve_dependencies(dir, &t, now, NULL, 0);
        if (!dependencies_done(&t))
            copy_str(err, sizeof(err), "cannot close a test with unfinished prerequisites");
        else if (!has_text(note_arg))
            copy_str(err, sizeof(err), "record the revision, check and actual result with --note");
    }
    if (*err) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, err);
        return 1;
    }

    char actor[MAX_SMALL_LEN];
    if (actor_arg && *actor_arg) sanitize_line(actor, sizeof(actor), actor_arg);
    else get_default_actor(actor, sizeof(actor));

    switch (kind) {
        case TRANS_RELEASE:
            ticket_record_handoff(&t, blocked ? "blocked" : "released");
            t.status = STATUS_OPEN;
            ticket_clear_claim(&t);
            break;
        case TRANS_DONE:
            t.handoff_reason[0] = t.handoff_by[0] = t.workspace_branch[0] = '\0';
            t.status = STATUS_DONE;
            ticket_clear_claim(&t);
            break;
        case TRANS_CANCEL:
            t.handoff_reason[0] = t.handoff_by[0] = t.workspace_branch[0] = '\0';
            t.status = STATUS_CANCELLED;
            ticket_clear_claim(&t);
            break;
        case TRANS_REOPEN:
            t.handoff_reason[0] = t.handoff_by[0] = t.workspace_branch[0] = '\0';
            t.status = STATUS_OPEN;
            ticket_clear_claim(&t);
            break;
    }
    t.updated_at = now;
    t.lease_expired = false;
    t.expired_reason[0] = '\0';

    StrBuf logmsg;
    sb_init(&logmsg);
    sb_append(&logmsg, cmd_name);
    if (note_arg && *note_arg) {
        PathRewriter rw;
        path_rewriter_init(&rw, dir);
        sb_append(&logmsg, ": ");
        rewrite_local_paths(&rw, note_arg, &logmsg);
        for (int i = 0; i < count; i++) {
            sb_append(&logmsg, " | implemented ");
            rewrite_local_paths(&rw, items[i], &logmsg);
        }
    }
    if (test_id) {
        sb_append(&logmsg, " | tests NOT RUN, pending ");
        sb_append(&logmsg, test_id);
    }
    ticket_append_log(&t, now, actor, logmsg.data);
    sb_free(&logmsg);

    bool saved = save_ticket_and_refresh(dir, &t);
    release_lock(lock_fd);

    if (!saved) {
        ticket_free(&t);
        print_error(as_json, "failed to save ticket");
        return 1;
    }

    if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        append_ticket_json(&sb, &t, now, true, dir);
        sb_append_char(&sb, '\n');
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        printf("%s -> %s\n", t.id, status_to_str(t.status));
    }

    ticket_free(&t);
    return 0;
}

static int cmd_update(const char *opt_dir, int argc, char **argv) {
    const char *id        = NULL;
    const char *type_arg  = NULL;
    const char *prio_arg  = NULL;
    const char *title_arg = NULL;
    const char *body_arg  = NULL;
    const char *by_arg    = NULL;
    const char *add_tags[MAX_TAGS];
    int add_tag_count = 0;
    const char *rm_tags[MAX_TAGS];
    int rm_tag_count = 0;
    const char *deps_arg = NULL;
    bool as_json = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket update <id> [--title TITLE] [--type TYPE] [--priority PRIO]\n"
                   "                         [--body TEXT|-] [--add-tag TAG] [--rm-tag TAG]\n"
                   "                         [--depends-on ID[,ID...] | --depends-on '']\n"
                   "                         [--by ACTOR] [--json]\n");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if ((strcmp(argv[i], "--type") == 0 || strcmp(argv[i], "-t") == 0) && i + 1 < argc) {
            type_arg = argv[++i];
        } else if ((strcmp(argv[i], "--priority") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc) {
            prio_arg = argv[++i];
        } else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
            title_arg = argv[++i];
        } else if ((strcmp(argv[i], "--body") == 0 || strcmp(argv[i], "-b") == 0) && i + 1 < argc) {
            body_arg = argv[++i];
        } else if (strcmp(argv[i], "--depends-on") == 0 && !deps_arg && i + 1 < argc) {
            deps_arg = argv[++i];
        } else if (strcmp(argv[i], "--add-tag") == 0 && i + 1 < argc) {
            if (add_tag_count < MAX_TAGS) add_tags[add_tag_count++] = argv[++i];
            else i++;
        } else if (strcmp(argv[i], "--rm-tag") == 0 && i + 1 < argc) {
            if (rm_tag_count < MAX_TAGS) rm_tags[rm_tag_count++] = argv[++i];
            else i++;
        } else if (strcmp(argv[i], "--by") == 0 && i + 1 < argc) {
            by_arg = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        } else if (argv[i][0] != '-' && !id) {
            id = argv[i];
        } else {
            print_error(as_json, "unexpected argument");
            return 1;
        }
    }

    if (!id || !is_valid_id(id)) {
        print_error(as_json, "missing or invalid ticket id");
        return 1;
    }

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed) || !existed) {
        print_error(as_json, "no .tickets directory found");
        return 1;
    }

    int lock_fd = acquire_lock(dir);
    if (lock_fd < 0) {
        print_error(as_json, "failed to acquire lock");
        return 1;
    }

    Ticket t;
    if (!load_ticket_file(dir, id, true, &t)) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, "ticket not found");
        return 1;
    }

    WorkerQueue original_queue = ticket_queue(&t);
    if (type_arg) {
        sanitize_line(t.type, sizeof(t.type), type_arg);
        for (char *p = t.type; *p; p++) *p = (char)tolower((unsigned char)*p);
        if (!is_valid_slug(t.type)) {
            release_lock(lock_fd);
            ticket_free(&t);
            print_error(as_json, "invalid --type");
            return 1;
        }
    }
    if (prio_arg) {
        if (!str_to_prio(prio_arg, &t.priority)) {
            release_lock(lock_fd);
            ticket_free(&t);
            print_error(as_json, "invalid --priority");
            return 1;
        }
    }
    if (deps_arg) {
        free(t.deps.items);
        t.deps = (Dependencies){0};
        char error[256] = "invalid --depends-on (expected comma-separated ticket IDs)";
        if (!parse_dependencies(&t.deps, deps_arg, strlen(deps_arg)) ||
            !validate_dependencies(dir, &t, error, sizeof(error))) {
            release_lock(lock_fd);
            ticket_free(&t);
            print_error(as_json, error);
            return 1;
        }
    }
    PathRewriter rw;
    path_rewriter_init(&rw, dir);
    if (title_arg) {
        rewrite_line(&rw, t.title, sizeof(t.title), title_arg);
    }
    if (body_arg) {
        sb_free(&t.body);
        sb_init(&t.body);
        if (strcmp(body_arg, "-") == 0) {
            if (!read_stdin_all(&t.body)) {
                release_lock(lock_fd);
                ticket_free(&t);
                print_error(as_json, "failed to read body from stdin");
                return 1;
            }
        } else {
            sb_append(&t.body, body_arg);
        }
        rewrite_local_paths_sb(&rw, &t.body);
    }
    for (int i = 0; i < add_tag_count; i++) ticket_add_tags_csv(&t, add_tags[i]);
    for (int i = 0; i < rm_tag_count; i++) ticket_remove_tag(&t, rm_tags[i]);
    if (t.status == STATUS_IN_PROGRESS && ticket_queue(&t) != original_queue) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, "release the active assignment before changing its worker role");
        return 1;
    }

    char actor[MAX_SMALL_LEN];
    if (by_arg) sanitize_line(actor, sizeof(actor), by_arg);
    else get_default_actor(actor, sizeof(actor));

    time_t now = time(NULL);
    t.updated_at = now;
    if (deps_arg) {
        const char *claim = getenv("AGENTICKET_CLAIM_TOKEN");
        const char *agent = getenv("AGENTICKET_AGENT");
        if (!by_arg && (!agent || !*agent) && claim && *claim && !strcmp(claim, t.claim_token))
            copy_str(actor, sizeof(actor), t.claimed_by);
        ticket_log_dependencies(&t, now, actor, "updated depends_on to");
    } else ticket_append_log(&t, now, actor, "updated");

    bool saved = save_ticket_and_refresh(dir, &t);
    release_lock(lock_fd);

    if (!saved) {
        ticket_free(&t);
        print_error(as_json, "failed to save ticket");
        return 1;
    }

    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));
    ticket_eval_lease(&t, now, local_host);

    if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        append_ticket_json(&sb, &t, now, true, dir);
        sb_append_char(&sb, '\n');
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        printf("Updated %s\n", t.id);
    }

    ticket_free(&t);
    return 0;
}

static int cmd_comment(const char *opt_dir, int argc, char **argv) {
    const char *id     = NULL;
    const char *by_arg = NULL;
    const char *msg    = NULL;
    bool as_json       = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket comment <id> <message> [--by ACTOR] [--json]\n");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if (strcmp(argv[i], "--by") == 0 && i + 1 < argc) {
            by_arg = argv[++i];
        } else if ((strcmp(argv[i], "--note") == 0 || strcmp(argv[i], "-m") == 0) && i + 1 < argc) {
            msg = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        } else if (argv[i][0] != '-') {
            if (!id) id = argv[i];
            else if (!msg) msg = argv[i];
        }
    }

    if (!id || !is_valid_id(id) || !msg || !*msg) {
        print_error(as_json, "usage: agenticket comment <id> <message>");
        return 1;
    }

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed) || !existed) {
        print_error(as_json, "no .tickets directory found");
        return 1;
    }

    int lock_fd = acquire_lock(dir);
    if (lock_fd < 0) {
        print_error(as_json, "failed to acquire lock");
        return 1;
    }

    Ticket t;
    if (!load_ticket_file(dir, id, true, &t)) {
        release_lock(lock_fd);
        ticket_free(&t);
        print_error(as_json, "ticket not found");
        return 1;
    }

    char actor[MAX_SMALL_LEN];
    if (by_arg) sanitize_line(actor, sizeof(actor), by_arg);
    else get_default_actor(actor, sizeof(actor));

    time_t now = time(NULL);
    t.updated_at = now;
    StrBuf note;
    sb_init(&note);
    PathRewriter rw;
    path_rewriter_init(&rw, dir);
    sb_append(&note, "note: ");
    rewrite_local_paths(&rw, msg, &note);
    ticket_append_log(&t, now, actor, note.data);
    sb_free(&note);

    bool saved = save_ticket_and_refresh(dir, &t);
    release_lock(lock_fd);

    if (!saved) {
        ticket_free(&t);
        print_error(as_json, "failed to save ticket");
        return 1;
    }

    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));
    ticket_eval_lease(&t, now, local_host);

    if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        append_ticket_json(&sb, &t, now, true, dir);
        sb_append_char(&sb, '\n');
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        printf("Comment added to %s\n", t.id);
    }

    ticket_free(&t);
    return 0;
}

static int cmd_reap(const char *opt_dir, int argc, char **argv) {
    bool dry_run = false;
    bool as_json = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket reap [--dry-run] [--json]\n");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        }
    }

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed)) {
        print_error(as_json, "could not resolve tickets directory");
        return 1;
    }
    if (!existed) {
        if (as_json) printf("{\"reaped\":0,\"tickets\":[]}\n");
        else printf("Reaped 0 expired tickets\n");
        return 0;
    }

    int lock_fd = dry_run ? -1 : acquire_lock(dir);
    if (!dry_run && lock_fd < 0) {
        print_error(as_json, "failed to acquire lock");
        return 1;
    }

    Ticket *list = NULL;
    size_t count = 0;
    if (!load_all_tickets(dir, true, &list, &count)) {
        if (lock_fd >= 0) release_lock(lock_fd);
        print_error(as_json, "failed to read tickets");
        return 1;
    }

    time_t now = time(NULL);
    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));

    StrBuf ids_json;
    sb_init(&ids_json);
    sb_append_char(&ids_json, '[');
    int reaped = 0;
    bool save_failed = false;

    for (size_t i = 0; i < count; i++) {
        Ticket *t = &list[i];
        ticket_eval_lease(t, now, local_host);
        if (!t->lease_expired) continue;

        if (!dry_run) {
            char msg[256];
            snprintf(msg, sizeof(msg), "reaped: claim by %s expired (%s)",
                     t->claimed_by[0] ? t->claimed_by : "unknown", t->expired_reason);
            ticket_record_handoff(t, t->expired_reason);
            t->status     = STATUS_OPEN;
            t->updated_at = now;
            ticket_clear_claim(t);
            ticket_append_log(t, now, "system", msg);
            if (!save_ticket_file(dir, t)) {
                fprintf(stderr, "agenticket: could not save %s while reaping\n", t->id);
                save_failed = true;
                continue;
            }
        }

        if (reaped > 0) sb_append_char(&ids_json, ',');
        sb_append_json_str(&ids_json, t->id);
        reaped++;
        if (!as_json) {
            printf("%s %s (%s)\n", dry_run ? "would reap" : "reaped", t->id, t->expired_reason);
        }
    }
    sb_append_char(&ids_json, ']');

    if (!dry_run) {
        refresh_overview_after_write(dir);
        release_lock(lock_fd);
    }

    if (as_json) {
        printf("{\"reaped\":%d,\"dry_run\":%s,\"tickets\":%s}\n",
               reaped, dry_run ? "true" : "false", ids_json.data);
    } else if (reaped == 0) {
        printf("Reaped 0 expired tickets\n");
    }

    sb_free(&ids_json);
    for (size_t i = 0; i < count; i++) ticket_free(&list[i]);
    free(list);
    return save_failed ? 1 : 0;
}

typedef struct {
    char name[MAX_SMALL_LEN];
    int  open_count;
    int  total_count;
} TypeBucket;

static int cmd_stats(const char *opt_dir, int argc, char **argv) {
    bool as_json = false;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: agenticket stats [--json]\n");
            return 0;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        }
    }

    char dir[MAX_PATH_BUF];
    bool existed = false;
    Ticket *list = NULL;
    size_t count = 0;

    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed)) {
        print_error(as_json, "could not resolve tickets directory");
        return 1;
    }
    if (existed) {
        if (!load_all_tickets(dir, false, &list, &count)) {
            print_error(as_json, "failed to read tickets");
            return 1;
        }
    }

    time_t now = time(NULL);
    char local_host[MAX_SMALL_LEN];
    get_local_host_id(local_host, sizeof(local_host));

    int c_open = 0, c_in_prog = 0, c_expired = 0, c_done = 0, c_cancel = 0;
    TypeBucket types[64];
    int type_count = 0;

    for (size_t i = 0; i < count; i++) {
        Ticket *t = &list[i];
        ticket_eval_lease(t, now, local_host);
        TicketStatus eff = ticket_effective_status(t);
        if (t->lease_expired) c_expired++;
        switch (eff) {
            case STATUS_OPEN:        c_open++;    break;
            case STATUS_IN_PROGRESS: c_in_prog++; break;
            case STATUS_DONE:        c_done++;    break;
            case STATUS_CANCELLED:   c_cancel++;  break;
        }

        int idx = -1;
        for (int j = 0; j < type_count; j++) {
            if (strcmp(types[j].name, t->type) == 0) { idx = j; break; }
        }
        if (idx < 0 && type_count < 64) {
            idx = type_count++;
            copy_str(types[idx].name, sizeof(types[idx].name), t->type);
            types[idx].open_count  = 0;
            types[idx].total_count = 0;
        }
        if (idx >= 0) {
            types[idx].total_count++;
            if (eff == STATUS_OPEN) types[idx].open_count++;
        }
    }

    if (as_json) {
        StrBuf sb;
        sb_init(&sb);
        char hdr[256];
        snprintf(hdr, sizeof(hdr),
                 "{\"total\":%zu,\"open\":%d,\"in_progress\":%d,\"expired\":%d,"
                 "\"done\":%d,\"cancelled\":%d,\"by_type\":{",
                 count, c_open, c_in_prog, c_expired, c_done, c_cancel);
        sb_append(&sb, hdr);
        for (int j = 0; j < type_count; j++) {
            if (j > 0) sb_append_char(&sb, ',');
            sb_append_json_str(&sb, types[j].name);
            char counts[64];
            snprintf(counts, sizeof(counts), ":{\"open\":%d,\"total\":%d}",
                     types[j].open_count, types[j].total_count);
            sb_append(&sb, counts);
        }
        sb_append(&sb, "}}\n");
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        printf("Total:       %zu\n", count);
        printf("Open:        %d (expired leases: %d)\n", c_open, c_expired);
        printf("In progress: %d\n", c_in_prog);
        printf("Done:        %d\n", c_done);
        printf("Cancelled:   %d\n", c_cancel);
        if (type_count > 0) {
            printf("\nBy type:\n");
            for (int j = 0; j < type_count; j++) {
                printf("  %-14s open=%d total=%d\n",
                       types[j].name, types[j].open_count, types[j].total_count);
            }
        }
    }

    for (size_t i = 0; i < count; i++) ticket_free(&list[i]);
    free(list);
    return 0;
}

/* Each assignment has a detached lease keeper. On cancellation the supervisor
 * signals its own keepers, which stop their harnesses before returning work. */
static volatile sig_atomic_t sw_stop;
static bool sw_keeper;

static void sw_interrupt(int sig) {
    if (!sw_stop) sw_stop = sig;
}

typedef struct SwAlloc {
    void *ptr;
    struct SwAlloc *older;
} SwAlloc;
static SwAlloc *sw_allocations;

/* Command-lifetime strings. Each queue scan and heartbeat releases its
 * temporary allocations; forked assignments own their private copy. */
static void *sw_keep(void *ptr) {
    SwAlloc *a = malloc(sizeof(*a));
    if (!ptr || !a) {
        perror("swarm allocation");
        exit(1);
    }
    a->ptr = ptr;
    a->older = sw_allocations;
    sw_allocations = a;
    return ptr;
}

static void sw_clear(SwAlloc *mark) {
    while (sw_allocations != mark) {
        SwAlloc *a = sw_allocations;
        sw_allocations = a->older;
        free(a->ptr);
        free(a);
    }
}

static char *sw_fmt(const char *fmt, ...) {
    if (!fmt) abort();
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (len < 0) {
        perror("swarm format");
        exit(1);
    }
    char *s = sw_keep(malloc((size_t)len + 1));
    va_start(ap, fmt);
    vsnprintf(s, (size_t)len + 1, fmt, ap);
    va_end(ap);
    return s;
}

static const char *sw_basename(const char *s) {
    const char *slash = strrchr(s, '/');
    return slash ? slash + 1 : s;
}

static char *sw_executable(const char *name) {
    const char *paths = getenv("PATH");
    if (strchr(name, '/')) paths = "";
    if (!paths) paths = "/bin:/usr/bin";
    for (;;) {
        const char *end = strchr(paths, ':');
        size_t len = end ? (size_t)(end - paths) : strlen(paths);
        char *path = len ? sw_fmt("%.*s/%s", (int)len, paths, name) : sw_fmt("%s", name);
        struct stat st;
        if (!access(path, X_OK) && !stat(path, &st) && S_ISREG(st.st_mode)) {
            /* Preserve the invoked basename for multicall harnesses. */
            if (*path == '/') return path;
            char cwd[MAX_PATH_BUF];
            return getcwd(cwd, sizeof(cwd)) ? sw_fmt("%s/%s", cwd, path) : NULL;
        }
        if (!end) return NULL;
        paths = end + 1;
    }
}

static int sw_wait(pid_t pid) {
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void sw_pause(long ms) {
    struct timespec delay = {ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&delay, NULL);
}

static void sw_exec(const char *cwd, const char *const *args) {
    if (cwd && chdir(cwd)) {
        perror(cwd);
        _exit(126);
    }
    execvp(args[0], (char *const *)args);
    perror(args[0]);
    _exit(127);
}

/* Pass argv directly. Capture stdout byte-for-byte, including NUL-delimited
 * Git paths. Diagnostics inherit the worker log or the supervisor terminal.
 * Optional input is written before any output is read, so the child must
 * consume its whole input first, as git hash-object --stdin does. */
static int sw_run_input(const char *cwd, const char *const *args, const StrBuf *in, StrBuf *out,
                        bool quiet) {
    int fd[2], in_fd[2] = {-1, -1};
    if (pipe(fd)) {
        perror("swarm pipe");
        return 1;
    }
    if (in && pipe(in_fd)) {
        perror("swarm pipe");
        close(fd[0]);
        close(fd[1]);
        return 1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(fd[0]);
        if (in) close(in_fd[1]);
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd < 0 || dup2(in ? in_fd[0] : nullfd, 0) < 0 || dup2(fd[1], 1) < 0 ||
            (quiet && dup2(nullfd, 2) < 0)) _exit(126);
        close(nullfd);
        close(fd[1]);
        if (in) close(in_fd[0]);
        sw_exec(cwd, args);
    }
    close(fd[1]);
    if (in) close(in_fd[0]);
    if (pid < 0) {
        close(fd[0]);
        if (in) close(in_fd[1]);
        perror("swarm fork");
        return 1;
    }
    bool written = true;
    if (in) {
        struct sigaction ignore = {0}, previous;
        ignore.sa_handler = SIG_IGN;
        sigaction(SIGPIPE, &ignore, &previous);
        for (size_t off = 0; off < in->len;) {
            ssize_t w = write(in_fd[1], in->data + off, in->len - off);
            if (w < 0 && errno == EINTR) continue;
            if (w < 0) {
                written = false;
                break;
            }
            off += (size_t)w;
        }
        close(in_fd[1]);
        sigaction(SIGPIPE, &previous, NULL);
    }
    char buf[8192];
    ssize_t n;
    do {
        n = read(fd[0], buf, sizeof(buf));
        if (n > 0 && out) sb_append_mem(out, buf, (size_t)n);
    } while (n > 0 || (n < 0 && errno == EINTR));
    close(fd[0]);
    int rc = sw_wait(pid);
    return n < 0 || !written ? 1 : rc;
}

static int sw_run_bounded(const char *cwd, const char *const *args, int seconds, StrBuf *out, bool quiet);

static int sw_run_io(const char *cwd, const char *const *args, StrBuf *out, bool quiet) {
    /* A hung terminal launcher or heartbeat must not swallow a cancellation. */
    if (sw_keeper) return sw_stop ? 1 : sw_run_bounded(cwd, args, 20, out, quiet);
    return sw_run_input(cwd, args, NULL, out, quiet);
}

#define SW_ARGS(...) ((const char *const[]){__VA_ARGS__, NULL})
static int sw_run(const char *cwd, const char *const *args, StrBuf *out) {
    return sw_run_io(cwd, args, out, false);
}

#define SW_RUN(cwd, ...) sw_run(cwd, SW_ARGS(__VA_ARGS__), NULL)

static char *sw_capture(const char *cwd, const char *const *args, bool quiet) {
    StrBuf out = {0};
    if (sw_run_io(cwd, args, &out, quiet)) {
        sb_free(&out);
        return NULL;
    }
    if (out.len && out.data[out.len - 1] == '\n') out.data[--out.len] = 0;
    return sw_keep(out.data ? out.data : strdup(""));
}

static char *sw_output(const char *cwd, const char *const *args) {
    return sw_capture(cwd, args, false);
}
#define SW_GIT(cwd, ...) sw_output(cwd, SW_ARGS("git", __VA_ARGS__))

static bool sw_run_base_check(const char *token, const char *branch, const Ticket *ticket) {
    const char *base = getenv("AGENTICKET_BASE"), *claim = getenv("AGENTICKET_CLAIM_TOKEN");
    if (!base || !*base || !claim || strcmp(token, claim) || !strcmp(branch, ticket->workspace_branch))
        return true;
    return (strlen(base) == 40 || strlen(base) == 64) && strspn(base, "0123456789abcdef") == strlen(base) &&
           !sw_run_io(NULL, SW_ARGS("git", "merge-base", "--is-ancestor", base, "HEAD"), NULL, true);
}

typedef struct {
    const char *base, *tip, *status, *offline_base;
    bool held;
} SyncResult;

static SyncResult sync_resolve(const char *root, const char *branch, bool advance);

typedef struct {
    const char *name, *binary, *model, *level, *label, *display, *harness_title;
} SwWorker;

typedef struct SwJob {
    const char *label;
    char id[MAX_SMALL_LEN], token[MAX_SMALL_LEN];
    char assignment_id[17];
    size_t prerequisites;
    char title[MAX_FIELD_LEN];
    time_t claimed_at;
    pid_t pid;
    struct SwJob *next;
} SwJob;

typedef struct {
    int limit, busy, active;
    bool once, failed, dashboard, restricted, keyboard, cancel, explain;
    WorkerQueue queue;
    size_t completed, failures;
    char notice[MAX_PATH_BUF + MAX_FIELD_LEN];
    char base[65], tracking[65], sync[MAX_FIELD_LEN];
    double retry;
    const char *cli, *root, *branch, *store, *backend, *supervise;
    StrBuf waiting;
    const char *desktop_space, *claude_dir, *worktree;
    const char *claude_env[6];
    char run_dir[MAX_PATH_BUF];
    SwWorker *workers;
    size_t nworkers, rotation;
    SwJob *jobs, *skipped;
} Swarm;

static const struct {
    const char *name, *title, *levels;
} sw_harnesses[] = {{"codex", "Codex", " none minimal low medium high xhigh max ultra "},
                    {"omp", "OMP", " off minimal low medium high xhigh max auto "},
                    {"pi", "Pi", " off minimal low medium high xhigh max "},
                    {"claude", "Claude", " low medium high xhigh max "},
                    {"agy", "Antigravity", " low medium high xhigh max "}};

static bool sw_worker(Swarm *s, const char *name, const char *selection, bool legacy) {
    if (!strcmp(name, "antigravity")) name = "agy";
    const char *levels = NULL, *model = selection, *level = "";
    const char *title = sw_basename(name);
    for (size_t i = 0; i < sizeof(sw_harnesses) / sizeof(sw_harnesses[0]); i++) {
        if (strcmp(name, sw_harnesses[i].name)) continue;
        levels = sw_harnesses[i].levels;
        title = sw_harnesses[i].title;
        break;
    }
    if (!levels && (!legacy || !strchr(name, '/'))) {
        fprintf(stderr, "swarm: unknown harness %s\n", name);
        return false;
    }
    const char *colon = strrchr(selection, ':');
    if (!legacy && colon) {
        if (colon == selection || !colon[1]) {
            fprintf(stderr, "swarm: expected MODEL or MODEL:LEVEL\n");
            return false;
        }
        const char *suffix = colon + 1;
        char *word = sw_fmt(" %s ", suffix);
        if (!strchr(suffix, ' ') && strstr(" off none minimal low medium high xhigh max ultra auto ", word)) {
            if (!levels || !strstr(levels, word)) {
                fprintf(stderr, "swarm: %s reasoning levels:%s\n", name, levels ? levels : "");
                return false;
            }
            model = sw_fmt("%.*s", (int)(colon - selection), selection);
            level = suffix;
        }
    }
    const char *label = *selection ? sw_fmt("%s:%s", name, selection) : name;
    const char *display = *selection ? label : sw_basename(name);
    if (!strcmp(name, "claude")) {
        display = !strncmp(model, "claude-", 7) ? model + 7 : model;
        if (!*display) display = "Claude";
        const char *families[] = {"Haiku", "Sonnet", "Opus"};
        for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
            size_t len = strlen(families[i]);
            if (strncasecmp(display, families[i], len)) continue;
            const char *version = display + len;
            if (!*version) display = families[i];
            else if (*version == '-') {
                const char *major = version + 1;
                size_t n = strspn(major, "0123456789");
                if (!n || n > 2) break;
                if (!major[n]) display = sw_fmt("%s %s", families[i], major);
                else if (major[n] == '-') {
                    const char *minor = major + n + 1;
                    size_t m = strspn(minor, "0123456789");
                    if (m && m <= 2 && !minor[m])
                        display = sw_fmt("%s %.*s.%s", families[i], (int)n, major, minor);
                }
            }
            break;
        }
        if (*level) display = sw_fmt("%s / %s", display, level);
    }
    s->workers[s->nworkers++] = (SwWorker){name, NULL, model, level, label, display, title};
    return true;
}

static bool sw_number(const char *arg, int *out) {
    char *end;
    errno = 0;
    long n = strtol(arg, &end, 10);
    if (errno || *end || n < 1 || n > INT_MAX) return false;
    *out = (int)n;
    return true;
}

static bool sw_parse(Swarm *s, int argc, char **argv, const char **dir) {
    s->workers = sw_keep(calloc((size_t)argc + 1, sizeof(*s->workers)));
    bool mode = false, access = false, test = false, isolated = false;
    for (int i = 0; i < argc; i++) {
        const char *arg = argv[i];
        const char *value = !strncmp(arg, "--", 2) ? strchr(arg, '=') : NULL;
        if (value) {
            arg = sw_fmt("%.*s", (int)(value - arg), arg);
            value++;
        }
        if (!strcmp(arg, "--explain")) {
            if (value) return false;
            s->explain = true;
        } else if (!strcmp(arg, "--test")) {
            if (value) return false;
            test = true;
        } else if (!strcmp(arg, "--isolated")) {
            if (value) return false;
            isolated = true;
        } else if (!strcmp(arg, "--shuffle")) {
            if (value) return false;
        } else if (!strcmp(arg, "--full-access") || !strcmp(arg, "--no-full-access")) {
            bool restricted = !strcmp(arg, "--no-full-access");
            if (value || (access && restricted != s->restricted)) return false;
            s->restricted = restricted;
            access = true;
        } else if (!strcmp(arg, "--once") || !strcmp(arg, "--watch")) {
            bool once = !strcmp(arg, "--once");
            if (value || (mode && once != s->once)) return false;
            s->once = once;
            mode = true;
        } else if (!strcmp(arg, "--tmux") || !strcmp(arg, "--plain") || !strcmp(arg, "--herdr") ||
                   !strcmp(arg, "--herdr-desktop")) {
            if (value || (s->backend && strcmp(s->backend, arg + 2))) return false;
            s->backend = arg + 2;
        } else if (!strcmp(arg, "--dir") || !strcmp(arg, "--supervise") ||
                   !strcmp(arg, "--worker")) {
            if (!value) {
                if (i + 1 == argc || argv[i + 1][0] == '-') return false;
                value = argv[++i];
            }
            if (!strcmp(arg, "--dir"))
                *dir = value;
            else if (!strcmp(arg, "--supervise")) {
                if (strcmp(value, "tmux") && strcmp(value, "herdr") && strcmp(value, "herdr-desktop")) return false;
                s->supervise = value;
            } else {
                char *name = sw_keep(strdup(value));
                char *model = strchr(name, ':');
                if (model) {
                    *model++ = 0;
                    if (!*model) return false;
                }
                if (!sw_worker(s, name, model ? model : "", true)) return false;
            }
        } else if (!strncmp(arg, "--", 2)) {
            if (!value) value = i + 1 < argc && argv[i + 1][0] != '-' ? argv[++i] : "";
            if (!sw_worker(s, arg + 2, value, false)) return false;
        } else if (s->limit || !sw_number(arg, &s->limit))
            return false;
    }
    if (isolated && !test) {
        fprintf(stderr, "swarm: --isolated requires --test\n");
        return false;
    }
    s->queue = isolated ? QUEUE_ISOLATED : test ? QUEUE_TEST : QUEUE_CODE;
    if (s->explain)
        return !s->limit && !s->nworkers && !s->backend && !s->supervise && !mode && !access;
    return s->limit && (s->nworkers || sw_worker(s, "codex", "", false));
}

static SwWorker *sw_next(Swarm *s) {
    if (s->rotation == s->nworkers) {
        for (size_t i = s->nworkers; i > 1; i--) {
            size_t j = (size_t)rand() % i;
            SwWorker tmp = s->workers[j];
            s->workers[j] = s->workers[i - 1];
            s->workers[i - 1] = tmp;
        }
        s->rotation = 0;
    }
    return &s->workers[s->rotation];
}

enum { SW_UNCONFIRMED = 5, SW_RETURNED = 6 };

/* A supervisor returning an interrupted assignment is independent of the
 * worker's completion policy. Check both identifiers under the write lock.
 * The lifecycle entry must not shadow the last real checkpoint in handoff. */
static int sw_return(const Swarm *s, const SwJob *job, const char *log) {
    int lock = acquire_lock(s->store);
    if (lock < 0) return SW_UNCONFIRMED;
    Ticket t;
    int result = 1; /* Another owner or a final transition won the race. */
    if (!load_ticket_file(s->store, job->id, true, &t)) result = SW_UNCONFIRMED;
    else if (t.status == STATUS_IN_PROGRESS && *job->token && *job->assignment_id &&
             !strcmp(t.claim_token, job->token) && !strcmp(t.assignment_id, job->assignment_id)) {
        ticket_record_handoff(&t, sw_stop ? "interrupted" : "worker_exit");
        ticket_clear_claim(&t);
        t.status = STATUS_OPEN;
        t.updated_at = time(NULL);
        const char *reason = sw_stop ? "Swarm interrupted" : "Worker stopped before completion";
        ticket_append_log(&t, t.updated_at, "swarm",
                          sw_fmt("%s. Ticket returned.%s%s", reason, log ? " Log " : "", log ? sw_basename(log) : ""));
        result = save_ticket_and_refresh(s->store, &t) ? SW_RETURNED : SW_UNCONFIRMED;
    }
    ticket_free(&t);
    release_lock(lock);
    return result;
}

static bool sw_char(JsonParser *jp, char c) {
    jp_skip_ws(jp);
    if (*jp->p != c) return false;
    jp->p++;
    return true;
}

static char *sw_string(JsonParser *jp) {
    StrBuf b = {0};
    if (!jp_parse_string(jp, &b) || (b.len && memchr(b.data, 0, b.len))) {
        sb_free(&b);
        return NULL;
    }
    return sw_keep(b.data ? b.data : strdup(""));
}

static bool sw_matches(const char *actual, const char *expected) {
    return actual && expected && !strcmp(actual, expected);
}

static const char *sw_member(const char *object, const char *name) {
    if (!object) return NULL;
    JsonParser jp = {object};
    if (!sw_char(&jp, '{')) return NULL;
    do {
        char *key = sw_string(&jp);
        if (!key || !sw_char(&jp, ':')) return NULL;
        jp_skip_ws(&jp);
        if (!strcmp(key, name)) return jp.p;
        if (!jp_skip_value(&jp, 0)) return NULL;
    } while (sw_char(&jp, ','));
    return NULL;
}

/* Model discovery is metadata-only. Some CLIs initialize a background service,
 * so bound the wait and capture output privately (it can include account data). */
static char *sw_catalog_output(const char *const *args, const char *request) {
    FILE *input = tmpfile(), *output = tmpfile();
    char *data = NULL;
    if (!input || !output || (request && fputs(request, input) == EOF) || fseek(input, 0, SEEK_SET)) goto done;
    pid_t pid = fork();
    if (pid == 0) {
        int nullfd = open("/dev/null", O_WRONLY);
        if (setpgid(0, 0) || nullfd < 0 || dup2(nullfd, 2) < 0 ||
            dup2(fileno(input), 0) < 0 || dup2(fileno(output), 1) < 0) _exit(126);
        close(nullfd);
        fclose(input);
        fclose(output);
        sw_exec(NULL, args);
    }
    if (pid < 0) goto done;
    (void)setpgid(pid, pid);
    int status;
    for (int tick = 0;; tick++) {
        pid_t ended = waitpid(pid, &status, WNOHANG);
        if (ended == pid) break;
        if (ended < 0 && errno != EINTR) goto done;
        if (tick >= 600) {
            kill(-pid, SIGKILL);
            sw_wait(pid);
            goto done;
        }
        sw_pause(50);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) || fseek(output, 0, SEEK_END)) goto done;
    long size = ftell(output);
    if (size <= 0 || size > 32*1024*1024 || fseek(output, 0, SEEK_SET)) goto done;
    data = sw_keep(malloc((size_t)size + 1));
    if (fread(data, 1, (size_t)size, output) != (size_t)size || memchr(data, 0, (size_t)size)) data = NULL;
    else data[size] = 0;
done:
    if (input) fclose(input);
    if (output) fclose(output);
    return data;
}

static void sw_catalog_add(StrBuf *names, const char *value) {
    if (value && *value) sb_append_mem(names, value, strlen(value) + 1);
}

static const char *sw_catalog_field(const char *object, const char *key) {
    JsonParser jp = {sw_member(object, key)};
    return jp.p ? sw_string(&jp) : NULL;
}

static bool sw_catalog_array(const char *models, const char *key, const char *alias, StrBuf *names) {
    JsonParser jp = {models};
    if (!jp.p || !sw_char(&jp, '[') || sw_char(&jp, ']')) return false;
    do {
        jp_skip_ws(&jp);
        if (*jp.p != '{') return false;
        sw_catalog_add(names, sw_catalog_field(jp.p, key));
        if (alias) sw_catalog_add(names, sw_catalog_field(jp.p, alias));
        if (!jp_skip_value(&jp, 0)) return false;
    } while (sw_char(&jp, ','));
    return sw_char(&jp, ']') && names->len;
}

static bool sw_load_catalog(const SwWorker *w, StrBuf *names) {
    const char *bin = w->binary;
    if (!strcmp(w->name, "claude")) {
        char *data = sw_catalog_output(SW_ARGS(bin, "-p", "--safe-mode", "--no-session-persistence",
            "--input-format", "stream-json", "--output-format", "stream-json", "--verbose", "--tools", ""),
            "{\"type\":\"control_request\",\"request_id\":\"models\",\"request\":{\"subtype\":\"initialize\"}}\n");
        char *cursor = NULL;
        for (char *line = data ? strtok_r(data, "\n", &cursor) : NULL; line; line = strtok_r(NULL, "\n", &cursor)) {
            const char *response = sw_member(line, "response");
            if (sw_matches(sw_catalog_field(response, "request_id"), "models") &&
                sw_matches(sw_catalog_field(response, "subtype"), "success"))
                return sw_catalog_array(sw_member(sw_member(response, "response"), "models"),
                                        "value", "resolvedModel", names);
        }
        return false;
    }
    if (!strcmp(w->name, "codex") || !strcmp(w->name, "omp")) {
        bool codex = !strcmp(w->name, "codex");
        char *data = sw_catalog_output(codex ? SW_ARGS(bin, "debug", "models") : SW_ARGS(bin, "models", "--json"), NULL);
        return sw_catalog_array(sw_member(data, "models"), codex ? "slug" : "selector", codex ? NULL : "id", names);
    }
    bool pi = !strcmp(w->name, "pi");
    char *data = sw_catalog_output(pi ? SW_ARGS(bin, "--list-models") : SW_ARGS(bin, "models"), NULL);
    char *cursor = NULL;
    bool table = false;
    for (char *line = data ? strtok_r(data, "\n", &cursor) : NULL; line; line = strtok_r(NULL, "\n", &cursor)) {
        char *fields = NULL;
        char *first = strtok_r(line, pi ? " \t\r" : "\t\r", &fields);
        char *second = strtok_r(NULL, pi ? " \t\r" : "\t\r", &fields);
        if (!first || !second) continue;
        if (pi) {
            if (!strcmp(first, "provider") && !strcmp(second, "model")) { table = true; continue; }
            if (!table || !strtok_r(NULL, " \t\r", &fields)) continue;
            sw_catalog_add(names, sw_fmt("%s/%s", first, second));
        }
        sw_catalog_add(names, pi ? second : first);
    }
    return names->len != 0;
}

/* Rank nearby names for the error message only. Keep the requested model
 * exact, including provider prefixes and punctuation, for dispatch. */
static size_t sw_model_distance(const char *a, const char *b) {
    size_t n = strlen(a), m = strlen(b);
    size_t row[MAX_SMALL_LEN];
    if (n >= MAX_SMALL_LEN || m >= MAX_SMALL_LEN) return SIZE_MAX;
    for (size_t j = 0; j <= m; j++) row[j] = j;
    for (size_t i = 1; i <= n; i++) {
        size_t diagonal = row[0];
        row[0] = i;
        for (size_t j = 1; j <= m; j++) {
            size_t above = row[j];
            size_t value = diagonal + (tolower((unsigned char)a[i-1]) != tolower((unsigned char)b[j-1]));
            if (above + 1 < value) value = above + 1;
            if (row[j-1] + 1 < value) value = row[j-1] + 1;
            row[j] = value;
            diagonal = above;
        }
    }
    return row[m];
}

static const char sw_model_separators[] = "-_/: ";

/* Prefer a component prefix, then a substring, then letters typed in order
 * within one component (e.g. "tr" or "ta" for "terra"). */
static size_t sw_fragment_score(const char *name, const char *fragment, size_t len) {
    size_t best = SIZE_MAX;
    for (const char *p = name; *p; p++) {
        bool start = p == name || strchr(sw_model_separators, p[-1]);
        if (!strncasecmp(p, fragment, len)) {
            if (start) return 0;
            best = 1;
        } else if (start && best > 2 && !strncasecmp(p, fragment, 1)) {
            size_t matched = 1;
            for (const char *q = p + 1; matched < len && *q && !strchr(sw_model_separators, *q); q++)
                if (!strncasecmp(q, fragment + matched, 1)) matched++;
            if (matched == len) best = 2;
        }
    }
    return best;
}

static size_t sw_model_score(const char *query, const char *name, const char *typo_name) {
    size_t worst = 0;
    const char *p = query + strspn(query, sw_model_separators);
    if (!*p) return SIZE_MAX;
    while (*p) {
        size_t len = strcspn(p, sw_model_separators);
        size_t score = sw_fragment_score(name, p, len);
        if (score == SIZE_MAX) {
            size_t distance = sw_model_distance(query, typo_name);
            return distance <= 1 + strlen(query)/3 ? 3 + distance : SIZE_MAX;
        }
        if (score > worst) worst = score;
        p += len;
        p += strspn(p, sw_model_separators);
    }
    return worst;
}

static bool sw_check_model(const SwWorker *w, const StrBuf *names) {
    enum { max_hits = 5 };
    struct { const char *name; size_t score; } hits[max_hits];
    size_t count = 0;
    for (size_t i = 0; i < names->len;) {
        const char *name = names->data + i;
        i += strlen(name) + 1;
        if (!strcmp(name, w->model)) return true;
        const char *compare = name;
        if (!strcmp(w->name, "claude") && !strncmp(name, "claude-", 6) && strncmp(w->model, "claude-", 6))
            compare += 6;
        size_t score = sw_model_score(w->model, name, compare);
        if (score == SIZE_MAX) continue;
        size_t pos = 0;
        while (pos < count && hits[pos].score <= score && strcmp(hits[pos].name, name)) pos++;
        if (pos == max_hits || (pos < count && !strcmp(hits[pos].name, name))) continue;
        if (count < max_hits) count++;
        memmove(hits + pos + 1, hits + pos, (count - pos - 1) * sizeof(*hits));
        hits[pos].name = name;
        hits[pos].score = score;
    }
    fprintf(stderr, "swarm: %s model '%s' not found.", w->name, w->model);
    const char *separator = *w->level ? ":" : "";
    if (count == 1) {
        fprintf(stderr, "\n       Did you mean --%s %s%s%s?", w->name, hits[0].name, separator, w->level);
    } else if (count > 1) {
        fputs("\n       Did you mean one of these?", stderr);
        for (size_t i = 0; i < count; i++)
            fprintf(stderr, "\n         --%s %s%s%s", w->name, hits[i].name, separator, w->level);
    }
    fputc('\n', stderr);
    return false;
}

static bool sw_check_models(const Swarm *s) {
    for (size_t h = 0; h < sizeof(sw_harnesses)/sizeof(sw_harnesses[0]); h++) {
        StrBuf names = {0};
        SwAlloc *mark = sw_allocations;
        bool ok = true;
        for (size_t i = 0; ok && i < s->nworkers; i++) {
            const SwWorker *w = &s->workers[i];
            if (!*w->model || strcmp(w->name, sw_harnesses[h].name)) continue;
            if (!names.len && !sw_load_catalog(w, &names)) {
                fprintf(stderr, "swarm: could not read the %s model catalog to verify '%s'. Check the harness version and sign-in.\n",
                        w->name, w->model);
                ok = false;
            } else ok = sw_check_model(w, &names);
        }
        sb_free(&names);
        sw_clear(mark);
        if (!ok) return false;
    }
    return true;
}

static const char *sw_quoted(const char *s) {
    StrBuf out = {0};
    sb_append_json_str(&out, s);
    return sw_keep(out.data);
}

/* Change one boolean, keeping all other Claude account data verbatim. */
static bool sw_claude_enable(StrBuf *state, const char *const *keys, size_t depth) {
    const char *raw = state->data;
    StrBuf out = {0};
    JsonParser jp = {raw};
    if (!jp_skip_value(&jp, 0)) return false;
    jp_skip_ws(&jp);
    if (*jp.p) return false;
    const char *obj = raw;
    for (size_t i = 0; i < depth; i++) {
        obj += strspn(obj, " \t\r\n");
        if (*obj != '{') return false;
        const char *value = sw_member(obj, keys[i]);
        if (!value) {
            const char *rest = obj + 1 + strspn(obj + 1, " \t\r\n");
            sb_append_mem(&out, raw, (size_t)(rest - raw));
            for (size_t n = i; n < depth; n++) {
                sb_append_json_str(&out, keys[n]);
                sb_append(&out, n + 1 == depth ? ":true" : ":{");
            }
            for (size_t n = i; n + 1 < depth; n++) sb_append_char(&out, '}');
            if (*rest != '}') sb_append_char(&out, ',');
            sb_append(&out, rest);
            break;
        }
        if (i + 1 == depth) {
            if (!strncmp(value, "true", 4)) return true;
            if (strncmp(value, "false", 5)) return false;
            sb_append_mem(&out, raw, (size_t)(value - raw));
            sb_append(&out, "true");
            sb_append(&out, value + 5);
            break;
        }
        obj = value;
    }
    if (!out.len) return false;
    sb_free(state);
    *state = out;
    return true;
}

#define SW_CLAUDE_STORAGE "CLAUDE_SECURESTORAGE_CONFIG_DIR"

static bool sw_claude_profile(Swarm *s, const SwWorker *w) {
    const char *home = getenv("HOME");
    const char *dir = getenv("CLAUDE_CONFIG_DIR");
    const char *storage = getenv(SW_CLAUDE_STORAGE);
    /* An Omarchy account dispatcher selects the profile when the CLI starts. */
    if ((!dir || !*dir) && strstr(w->binary, "/omarchy/agent-accounts/bin/claude")) {
        dir = sw_output(NULL, SW_ARGS("omarchy-agent-account-home", "claude"));
        if (!dir) return false;
    }
    if ((!dir || !*dir) && (!home || !*home)) return false;
    if (dir && *dir) {
        mode_t mask = umask(077);
        bool exists = ensure_dir(dir);
        umask(mask);
        char *resolved = exists ? realpath(dir, NULL) : NULL;
        if (!resolved) { perror(dir); return false; }
        s->claude_dir = sw_keep(resolved);
    }
    /* Claude uses an empty override for the default store, even with a
     * private CLAUDE_CONFIG_DIR. Keep an explicit override (including "")
     * and preserve absolute path spelling for path-keyed Keychain entries.
     * Resolve relative paths before the worker changes directories. */
    if (!storage) storage = dir ? dir : "";
    if (*storage && *storage != '/') {
        char cwd[MAX_PATH_BUF];
        if (!getcwd(cwd, sizeof(cwd))) { perror("swarm cwd"); return false; }
        storage = sw_fmt("%s/%s", cwd, storage);
    }
    /* A persistent mux may have another account selected. Pin the caller's
     * profile across both the Supervisor and worker terminal boundaries.
     * Claude's implicit main profile stores its JSON directly under HOME. */
    int n = 0;
    if (s->claude_dir) {
        s->claude_env[n++] = sw_fmt("CLAUDE_CONFIG_DIR=%s", s->claude_dir);
    } else {
        s->claude_env[n++] = "-u";
        s->claude_env[n++] = "CLAUDE_CONFIG_DIR";
        s->claude_env[n++] = "OMARCHY_AGENT_CLAUDE_HOME=";
    }
    if (home && *home) s->claude_env[n++] = sw_fmt("HOME=%s", home);
    s->claude_env[n++] = sw_fmt(SW_CLAUDE_STORAGE "=%s", storage);
    return true;
}

/* Workspace trust and LSP recommendations live in Claude's account state,
 * outside --settings. Validate before claiming and take a fresh snapshot in
 * each pane. Never write these decisions back to the caller's account. */
static bool sw_claude_state(const char *root, const char *home, const char *dir, bool full, StrBuf *state) {
    const char *profile = dir ? dir : sw_fmt("%s/.claude", home);
    const char *path = sw_fmt("%s/.claude.json", dir ? dir : home);
    const char *legacy = sw_fmt("%s/.config.json", profile);
    struct stat st;
    if (!stat(legacy, &st) && S_ISREG(st.st_mode) && st.st_size > 0) path = legacy;
    if (lstat(path, &st) == 0) {
        if (stat(path, &st) || !S_ISREG(st.st_mode) || !read_entire_file(path, state)) return false;
    } else if (errno == ENOENT) sb_append(state, "{}");
    else return false;
    /* Linked checkouts share the main checkout's trust key. */
    const char *list = SW_GIT(root, "worktree", "list", "--porcelain", "-z");
    return list && !strncmp(list, "worktree ", 9) && state->len && !memchr(state->data, 0, state->len) &&
           sw_claude_enable(state, SW_ARGS("projects", list + 9, "hasTrustDialogAccepted"), 3) &&
           (!full || (sw_claude_enable(state, SW_ARGS("lspRecommendationDisabled"), 1) &&
                      sw_claude_enable(state, SW_ARGS("hasCompletedOnboarding"), 1)));
}

static bool sw_prepare_claude(Swarm *s) {
    StrBuf state = {0};
    bool ok = sw_claude_state(s->root, getenv("HOME"), s->claude_dir, !s->restricted, &state);
    sb_free(&state);
    if (!ok) fprintf(stderr, "swarm: could not prepare Claude workspace trust\n");
    return ok;
}

/* A session plugin can expose installed language servers without changing
 * enabledPlugins or installing anything into the user's account. Resolve
 * programs against the launch PATH. Claude starts them on matching files.
 * No marketplace download or executable arguments from a repo are needed. */
static const char *sw_claude_lsp(const char *dir) {
    static const struct {
        const char *program, *arg, *extensions;
    } servers[] = {
        {"rust-analyzer", NULL, "{\".rs\":\"rust\"}"},
        {"clangd", "--background-index",
         "{\".c\":\"c\",\".h\":\"c\",\".cc\":\"cpp\",\".cpp\":\"cpp\",\".cxx\":\"cpp\","
         "\".hpp\":\"cpp\",\".hxx\":\"cpp\",\".C\":\"cpp\",\".H\":\"cpp\",\".hh\":\"cpp\"}"},
        {"gopls", NULL, "{\".go\":\"go\"}"},
        {"pyright-langserver", "--stdio", "{\".py\":\"python\",\".pyi\":\"python\"}"},
        {"typescript-language-server", "--stdio",
         "{\".ts\":\"typescript\",\".tsx\":\"typescriptreact\",\".js\":\"javascript\",\".jsx\":\"javascriptreact\",\".mts\":\"typescript\","
         "\".cts\":\"typescript\",\".mjs\":\"javascript\",\".cjs\":\"javascript\"}"},
        {"csharp-ls", NULL, "{\".cs\":\"csharp\"}"},
        {"jdtls", NULL, "{\".java\":\"java\"}"},
        {"kotlin-lsp", "--stdio", "{\".kt\":\"kotlin\",\".kts\":\"kotlin\"}"},
        {"lua-language-server", NULL, "{\".lua\":\"lua\"}"},
        {"intelephense", "--stdio", "{\".php\":\"php\"}"},
        {"ruby-lsp", NULL, "{\".rb\":\"ruby\",\".rake\":\"ruby\",\".gemspec\":\"ruby\",\".ru\":\"ruby\",\".erb\":\"erb\"}"},
        {"sourcekit-lsp", NULL, "{\".swift\":\"swift\"}"},
    };
    StrBuf json = {0};
    for (size_t i = 0; i < sizeof(servers)/sizeof(servers[0]); i++) {
        const char *executable = sw_executable(servers[i].program);
        if (!executable) continue;
        sb_append_char(&json, json.len ? ',' : '{');
        sb_append_json_str(&json, servers[i].program);
        sb_append(&json, ":{\"command\":");
        sb_append_json_str(&json, executable);
        if (servers[i].arg) sb_append(&json, sw_fmt(",\"args\":[\"%s\"]", servers[i].arg));
        sb_append(&json, ",\"extensionToLanguage\":");
        sb_append(&json, servers[i].extensions);
        sb_append_char(&json, '}');
    }
    if (!json.len) return NULL;
    sb_append_char(&json, '}');
    const char *plugin = sw_fmt("%s/agenticket-lsp", dir);
    bool ok = !mkdir(plugin, 0700) && write_file_atomic_mode(sw_fmt("%s/.lsp.json", plugin), json.data, json.len, 0600);
    sb_free(&json);
    if (!ok) fprintf(stderr, "swarm: could not enable Claude language servers for this pane\n");
    return ok ? plugin : NULL;
}

/* The pane owns this directory until the harness exits, even if its
 * supervisor has already detached. Share skills and transcripts by reference.
 * Claude atomically replaces credentials and creates locks beside them, so
 * those must live in the original store, never behind per-file symlinks. */
static bool sw_claude_pane(const char *root, const char *home, const char *dir, bool full,
                           const char *temporary, const char **plugin) {
    StrBuf state = {0};
    bool ok = sw_claude_state(root, home, dir, full, &state) &&
              write_file_atomic_mode(sw_fmt("%s/.claude.json", temporary), state.data, state.len, 0600);
    sb_free(&state);
    if (!ok) return false;
    const char *profile = dir ? dir : sw_fmt("%s/.claude", home);
    mode_t mask = umask(077);
    ok = ensure_dir(profile) && ensure_dir(sw_fmt("%s/projects", profile));
    umask(mask);
    if (!ok) return false;
    DIR *d = opendir(profile);
    if (!d) return false;
    struct dirent *entry;
    while ((entry = readdir(d))) {
        const char *name = entry->d_name;
        if (!strncmp(name, ".credentials.json", 17) || !strncmp(name, ".oauth_refresh.lock", 19) ||
            !strncmp(name, ".storage-write.lock", 19)) continue;
        if (!strcmp(name, ".") || !strcmp(name, "..") || !strncmp(name, ".claude.json", 12) ||
            !strncmp(name, ".config.json", 12) || !strcmp(name, "backups") || !strcmp(name, "agenticket-lsp")) continue;
        const char *from = sw_fmt("%s/%s", profile, name);
        const char *to = sw_fmt("%s/%s", temporary, name);
        if (!strcmp(name, "settings.json")) {
            /* A choice made in the UI can also save a user preference. */
            StrBuf settings = {0};
            struct stat st;
            ok = !stat(from, &st) && S_ISREG(st.st_mode) && read_entire_file(from, &settings) &&
                 write_file_atomic_mode(to, settings.data, settings.len, 0600);
            sb_free(&settings);
        } else {
            ok = symlink(from, to) == 0;
        }
        if (!ok) break;
    }
    closedir(d);
    if (full && ok) *plugin = sw_claude_lsp(temporary);
    return ok;
}

/* A different worker's handoff must never evict a rate-limited session. */
static bool sw_blocked(const Ticket *t, const char *assignment_id) {
    return t->status == STATUS_OPEN && !strcmp(t->handoff_reason, "blocked") &&
           *assignment_id && !strcmp(t->assignment_id, assignment_id);
}

static TicketStatus sw_assignment_status(const Swarm *s, const Ticket *claimed, bool *blocked) {
    Ticket current;
    bool found = load_ticket_file(s->store, claimed->id, false, &current);
    TicketStatus status = found ? current.status : STATUS_OPEN;
    if (blocked) *blocked = found && sw_blocked(&current, claimed->assignment_id);
    if (status == STATUS_IN_PROGRESS && strcmp(current.claim_token, claimed->claim_token))
        status = STATUS_OPEN;
    ticket_free(&current);
    return status;
}

/* A released worker can remain alive through a rate-limit reset and then
 * reclaim its ticket. Keep watching it, but only renew the original lease. */
static bool sw_renew(Swarm *s, const Ticket *t, time_t *renew) {
    time_t now = time(NULL);
    if (now < *renew) return true;
    *renew = now + 60;
    if (sw_assignment_status(s, t, NULL) != STATUS_IN_PROGRESS) return true;
    int rc = SW_RUN(s->root, s->cli, "--dir", s->store, "heartbeat", t->id,
                    "--token", t->claim_token, "--ttl", "30m");
    if (!rc || rc == 3) return true;
    /* A release or close can race the heartbeat. */
    return sw_assignment_status(s, t, NULL) != STATUS_IN_PROGRESS;
}

static bool sw_end_tree(pid_t harness, int *status);

static int sw_monitor_harness(pid_t pid, const Ticket *t, Swarm *s) {
    time_t renew = time(NULL) + 60;
    for (;;) {
        int status;
        pid_t ended = waitpid(pid, &status, WNOHANG);
        if (ended == pid) {
            kill(-pid, SIGKILL);
            if (!sw_end_tree(0, &status)) return SW_UNCONFIRMED;
            if (WIFEXITED(status) && !WEXITSTATUS(status)) return 0;
            fprintf(stderr, "swarm: worker exited with status %d\n",
                    WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
            return 1;
        }
        if (ended < 0 && errno != EINTR) return SW_UNCONFIRMED;
        if (sw_stop || !sw_renew(s, t, &renew))
            return sw_end_tree(pid, &status) ? 1 : SW_UNCONFIRMED;
        sw_pause(200);
    }
}

static int sw_interactive(const Ticket *t, const SwWorker *w, Swarm *s, const char *const *args);

static const char sw_claude_settings[] =
    "{\"skipDangerousModePermissionPrompt\":true,\"enableAllProjectMcpServers\":true,"
    "\"permissions\":{\"denyInsteadOfPrompting\":true}}";

static const char *sw_unattended_prompt(const char *assignment) {
    return sw_fmt("%s\nThis swarm is unattended. Follow the ticket and repository instructions. "
                  "Decide routine questions yourself. Default to yes for relevant tools and setup "
                  "within the ticket's scope. Use noninteractive commands. Keep your claim during "
                  "automatic rate-limit waits. The swarm renews it.\n"
                  "If .agenticket-require-completion exists, use done --implemented 'N=evidence' once per "
                  "numbered item (1 if unnumbered) and --note with revision and actual test status. "
                  "If a concrete blocker prevents further progress, "
                  "use release --blocked --note with the blocker, attempts and next action. "
                  "Publish the record and exit. Never resume after a final handoff.", assignment);
}

static int sw_harness(const Ticket *t, const SwWorker *w, Swarm *s) {
    const char *prompt = sw_fmt("Work on ticket %s.", t->id);
    if (!strchr(w->name, '/'))
        prompt = sw_fmt("%s\nPreserve any handoff. For a fresh Git worktree use $AGENTICKET_WORKTREE "
                        "under ~/.worktrees/ at %s ($AGENTICKET_BASE). After publication remove your "
                        "own clean, fully pushed worktree when unused, following the agenticket skill.",
                        prompt, s->base);
    if (s->queue != QUEUE_CODE) {
        prompt = sw_fmt("%s\nTest worker. %s Run only the assigned checks and record the revision, commands and "
                        "observations. Do not edit product code or tests. Let healthy checks finish. Never add a "
                        "shell timeout or tool deadline to a test. Start long checks as background jobs from the "
                        "outset, monitor progress and collect the actual exit status. A polling timeout is not "
                        "a test failure. Keep stall detection, operation timeouts and performance assertions. "
                        "Preserve evidence on a stall or interruption. Never restart a running check or retry "
                        "an unchanged failure. Only close after a pass. On failure "
                        "file or reuse a bug for a coding worker, add it to this ticket's dependencies, "
                        "preserve existing dependencies, publish the records and hand off with release --blocked "
                        "--note. Never create a follow-up smoke test for a test ticket.", prompt,
                        s->queue == QUEUE_ISOLATED
                            ? "Isolated queue. Confirm the dedicated runner and required hardware before measuring."
                            : "Ordinary queue. Leave dedicated hardware and isolated measurements to --test --isolated.");
    } else if (defer_tests(s->store)) {
        prompt = sw_fmt("%s\nCoding worker. Implement every requirement and write its regression tests. "
                        "Do not run tests or smoke checks. Review and publish the implementation. "
                        "Create or reuse an open smoke ticket with --type test --depends-on %s and a body "
                        "giving the revision, setup, exact check and expected observations. Follow the project "
                        "handoff instructions. Use done --test-ticket ID and publish both tickets.", prompt, t->id);
    } else if (!s->restricted && !strchr(w->name, '/')) {
        prompt = sw_fmt("%s\nImplement every requirement and its regression coverage. Take the time needed to finish. "
                        "A focused smoke check limits test execution only. Never close or hand off a partial slice "
                        "to fit one session. Review each requirement against the code before closing. "
                        "Keep working through fixable failures.", prompt);
    }
    const char *args[24] = {0};
    int n = 0;
    bool claude = !strcmp(w->name, "claude"), agy = !strcmp(w->name, "agy");
    /* sw_claude_command consumes this profile prefix in the destination
     * pane so it can also support supervisors launched by an older binary. */
    if (claude && s->claude_env[0]) {
        args[n++] = "env";
        for (size_t i = 0; s->claude_env[i]; i++) args[n++] = s->claude_env[i];
    }
    args[n++] = w->binary;
    bool codex = !strcmp(w->name, "codex");
    if (codex) {
        if (!s->supervise) args[n++] = "exec";
        if (s->supervise) {
            args[n++] = "-c";
            args[n++] = sw_fmt("projects={%s={trust_level=\"trusted\"}}", sw_quoted(s->root));
        }
    } else if (agy && s->supervise) {
        args[n++] = "--settings";
        args[n++] = sw_fmt("{\"trustedWorkspaces\":[%s]}", sw_quoted(s->root));
    } else if (!agy && !s->supervise && !strchr(w->name, '/'))
        args[n++] = "-p";
    if (*w->model) {
        args[n++] = "--model";
        args[n++] = w->model;
    }
    if (*w->level) {
        args[n++] = codex ? "-c" : (claude || agy) ? "--effort" : "--thinking";
        args[n++] = codex ? sw_fmt("model_reasoning_effort=\"%s\"", w->level) : w->level;
    }
    /* Swarm workers run without approval prompts unless --no-full-access is
     * given. The bypass is passed to this worker process only; the user's
     * normal sessions keep their own settings. */
    if (!s->restricted && !strchr(w->name, '/')) {
        /* Interactive Claude gets both the policy and guidance at pane startup. */
        if (!claude || !s->supervise) prompt = sw_unattended_prompt(prompt);
        if (claude && !s->supervise) {
            args[n++] = "--settings";
            args[n++] = sw_claude_settings;
        } else if (codex && s->supervise) {
            args[n++] = "-c";
            args[n++] = "notice.hide_full_access_warning=true";
            args[n++] = "-c";
            args[n++] = "notice.hide_rate_limit_model_nudge=true";
            args[n++] = "-c";
            args[n++] = "check_for_update_on_startup=false";
            args[n++] = "-c";
            args[n++] = "features.default_mode_request_user_input=false";
        } else if (!strcmp(w->name, "omp") && s->supervise) {
            /* OMP reads per-run overlays from a file, even for one setting. */
            static const char config[] = "startup:\n  setupWizard: false\n  checkUpdate: false\nask:\n  enabled: false\n";
            const char *path = sw_fmt("%s/omp.yml", s->run_dir);
            if (!write_file_atomic_mode(path, config, sizeof(config) - 1, 0600)) {
                perror(path);
                return 1;
            }
            args[n++] = "--config";
            args[n++] = path;
        }
        if (codex) args[n++] = "--dangerously-bypass-approvals-and-sandbox";
        else if (claude || agy) args[n++] = "--dangerously-skip-permissions";
        else if (!strcmp(w->name, "omp")) args[n++] = "--auto-approve";
        else if (!strcmp(w->name, "pi")) args[n++] = "--approve";
    }
    if (agy) args[n++] = s->supervise ? "-i" : "-p";
    args[n] = prompt;
    if (sw_stop) return 1;
    if (s->supervise) return sw_interactive(t, w, s, args);
#ifdef __linux__
    /* A plain worker can also leave background tools in separate sessions. */
    (void)prctl(PR_SET_CHILD_SUBREAPER, 1);
#endif
    pid_t pid = fork();
    if (pid == 0) {
        if (setpgid(0, 0)) _exit(126);
        if (setenv("AGENTICKET_CLAIM_TOKEN", t->claim_token, 1) || setenv("AGENTICKET_CLI", s->cli, 1) ||
            setenv("AGENTICKET_BASE", s->base, 1) || setenv("AGENTICKET_WORKTREE", s->worktree, 1)) _exit(126);
        sw_exec(s->root, args);
    }
    if (pid < 0) { perror("swarm fork"); return 1; }
    (void)setpgid(pid, pid);
    return sw_monitor_harness(pid, t, s);
}

static void sw_quote(StrBuf *b, const char *s) {
    sb_append(b, " '");
    for (; *s; s++) {
        if (*s == '\'')
            sb_append(b, "'\\''");
        else
            sb_append_char(b, *s);
    }
    sb_append_char(b, '\'');
}

static const char *sw_command(const char *const *args) {
    StrBuf b = {0};
    for (size_t i = 0; args[i]; i++)
        sw_quote(&b, args[i]);
    return sw_keep(b.data);
}

static char *sw_text(const char *object, const char *name) {
    const char *value = sw_member(object, name);
    if (!value) return NULL;
    JsonParser jp = {value};
    return sw_string(&jp);
}

static char *sw_herdr_id(const char *response, const char *object, const char *field) {
    return sw_text(sw_member(sw_member(response, "result"), object), field);
}

static const char *sw_herdr_io(const char *session, const char *const *params, bool quiet) {
    const char *args[20] = {"herdr"};
    size_t i = 1;
    if (session) {
        args[i++] = "--session";
        args[i++] = session;
    }
    for (; *params && i < 19; params++)
        args[i++] = *params;
    return *params ? NULL : sw_capture(NULL, args, quiet);
}

static const char *sw_herdr(const char *session, const char *const *params) {
    return sw_herdr_io(session, params, false);
}

static int sw_clip(StrBuf *out, const char *text, int width);

static const char *sw_json_argv(const char *const *args) {
    StrBuf b = {0};
    sb_append_char(&b, '[');
    for (size_t i = 0; args[i]; i++) {
        if (i) sb_append_char(&b, ',');
        sb_append_json_str(&b, args[i]);
    }
    sb_append_char(&b, ']');
    return sw_keep(b.data);
}

static bool sw_desktop_open(void) {
    return !sw_run_io(NULL, SW_ARGS("herdr-app", "ls"), NULL, true);
}

static bool sw_desktop_ready(void) {
    if (sw_desktop_open()) return true;
    pid_t pid = fork();
    if (pid < 0) { perror("herdr-app"); return false; }
    if (!pid) {
        int fd = open("/dev/null", O_RDWR);
        if (fd < 0 || setsid() < 0) _exit(1);
        for (int i = 0; i < 3; i++)
            if (dup2(fd, i) < 0) _exit(1);
        close(fd);
        sw_exec(NULL, SW_ARGS("herdr-app"));
    }
    for (int i = 0; i < 100; i++) {
        if (sw_desktop_open()) return true;
        int status;
        if (pid > 0 && waitpid(pid, &status, WNOHANG) == pid) {
            if (status) break;
            pid = -1; /* A launcher may hand off the window. */
        }
        sw_pause(100);
    }
    fprintf(stderr, "swarm: could not open Herdr Desktop; start herdr-app in your graphical session\n");
    return false;
}

/* ls can succeed before the window has connected to its layout. Only retry
 * an explicit rejection: a lost response may already have started a terminal. */
static const char *sw_desktop_create(const char *const *args) {
    const char *unavailable = "This machine's layout is unavailable. Try again when it reconnects.";
    for (int attempt = 0; ; attempt++) {
        StrBuf reply = {0};
        int rc = sw_run(NULL, args, &reply);
        if (!rc) return sw_keep(reply.data ? reply.data : strdup(""));
        const char *error = sw_text(reply.data, "error");
        bool retry = rc == 1 && sw_matches(error, unavailable) && attempt < 50;
        if (!retry)
            fprintf(stderr, "swarm: Herdr Desktop %s failed (exit %d): %s\n", args[2], rc,
                    error ? error : reply.len ? reply.data : "no response");
        sb_free(&reply);
        if (!retry || sw_stop) return NULL;
        sw_pause(100);
    }
}

static bool sw_open_worker(Swarm *s, const Ticket *t, const SwWorker *w, const char *socket_path,
                           const char **desktop_terminal, const char **herdr_pane) {
    StrBuf caption = {0};
    sw_clip(&caption, t->title, 26);
    const char *title = caption.data ? sw_keep(caption.data) : t->id;
    if (s->desktop_space) {
        const char *agent = strchr(w->name, '/') ? "worker" : w->name;
        const char *const *args = SW_ARGS(s->cli, "swarm", "--desktop-worker", socket_path, agent);
        if (sw_desktop_open()) {
            const char *reply = sw_desktop_create(SW_ARGS("herdr-app", "do", "tab.new", "--space", s->desktop_space,
                    "--focus", "false", "--name", title, "--folder", s->root, "--argv", sw_json_argv(args)));
            const char *value = sw_member(reply, "terminal");
            JsonParser jp = {value};
            *desktop_terminal = value ? sw_string(&jp) : NULL;
            return *desktop_terminal && **desktop_terminal;
        }
        /* The core keeps dispatching while the desktop window is closed.
         * Its space label makes this terminal visible when the window reopens. */
        return !SW_RUN(NULL, "hc", "run", "--bg", "--outlive-parent", "--no-notify", "--cwd", s->root,
                       "--label", sw_fmt("herdr.space=%s", s->desktop_space), "--label", sw_fmt("where=%s", title),
                       "--", args[0], args[1], args[2], args[3], args[4]);
    }
    if (!strcmp(s->supervise, "tmux")) {
        const char *pane = getenv("TMUX_PANE");
        if (!pane) return false;
        char *session = sw_output(NULL, SW_ARGS("tmux", "display-message", "-p", "-t", pane, "#{session_id}"));
        return session && !SW_RUN(NULL, "tmux", "new-window", "-d", "-t", sw_fmt("%s:", session),
                                  "-n", title, "-c", s->root, s->cli, "swarm", "--pane-worker", socket_path);
    }
    const char *workspace = getenv("HERDR_WORKSPACE_ID");
    if (!workspace) return false;
    const char *tab = sw_herdr(NULL, SW_ARGS("tab", "create", "--workspace", workspace, "--label", title,
                                             "--cwd", s->root, "--no-focus"));
    char *pane = sw_herdr_id(tab, "root_pane", "pane_id");
    if (!pane) return false;
    if (!sw_herdr(NULL, SW_ARGS("pane", "run", pane, sw_command(
            SW_ARGS("exec", s->cli, "swarm", "--pane-worker", socket_path))))) {
        sw_herdr(NULL, SW_ARGS("pane", "close", pane));
        return false;
    }
    /* Native integrations can supply their own lifecycle events too. */
    const char *agent = sw_basename(w->name);
    if (sw_herdr(NULL, SW_ARGS("pane", "report-agent", pane, "--source", "agenticket",
                               "--agent", agent, "--state", "working", "--message", title)))
        sw_herdr(NULL, SW_ARGS("pane", "report-metadata", pane, "--source", "agenticket", "--agent", agent,
                               "--display-agent", w->display, "--title", title));
    *herdr_pane = pane;
    return true;
}

/* Each pane owns a real controlling terminal. Its connection to the detached
 * lease keeper carries the launch environment, argv and lifecycle signals. */
static bool sw_transfer(int fd, void *data, size_t size, bool sending) {
    char *p = data;
    while (size) {
        ssize_t n = sending ? write(fd, p, size) : read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static int sw_readable(int fd, int milliseconds) {
    struct pollfd p = {fd, POLLIN, 0};
    int ready;
    do { ready = poll(&p, 1, milliseconds); } while (ready < 0 && errno == EINTR);
    return ready;
}

/* Bound the race between checking the signal flag and entering poll, even
 * when the mux hasn't connected yet or the idle polling interval is long. */
static int sw_wait_pane(int fd, int milliseconds) {
    while (!sw_stop && milliseconds > 0) {
        int slice = milliseconds > 200 ? 200 : milliseconds;
        int ready = sw_readable(fd, slice);
        if (ready) return ready;
        milliseconds -= slice;
    }
    return 0;
}

static int sw_pane_socket(const char *path, bool server) {
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) return -1;
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("swarm pane socket"); return -1; }
    bool ok = server ? !bind(fd, (struct sockaddr *)&addr, sizeof(addr)) && !listen(fd, 1)
                     : !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (ok && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0) return fd;
    perror("swarm pane connection");
    close(fd);
    return -1;
}

/* After a ticket closes, Herdr sessions stay open for publication and
 * follow-ups without holding a slot. */
#define SW_CLOSE 'C'
static bool sw_unpublished;

/* Closing the socket alone would race the pane's process-tree cleanup. */
static int sw_close_pane(int fd) {
    char request = SW_CLOSE, ack;
    (void)sw_transfer(fd, &request, 1, true);
    if (sw_readable(fd, 5500) > 0 && sw_transfer(fd, &ack, 1, false) &&
        (ack == '0' || ack == '1')) return 0;
    return SW_UNCONFIRMED;
}

static double sw_now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

/* Seconds; the overrides exist so tests need not wait a minute. */
static double sw_setting(const char *name, double fallback) {
    const char *value = getenv(name);
    char *end;
    if (!value || !*value) return fallback;
    errno = 0;
    double seconds = strtod(value, &end);
    return errno || *end || !(seconds > 0) || seconds > 604800 ? fallback : seconds;
}

typedef struct {
    char upstream[MAX_FIELD_LEN], path[MAX_PATH_BUF], local[32], remote[32];
} SwRecord;

/* Read whatever a non-blocking pipe holds now. */
static void sw_drain(int fd, StrBuf *out) {
    char buf[8192];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR))
        if (n > 0) sb_append_mem(out, buf, (size_t)n);
}

/* Run a bounded command without credential prompts. Without out, its output
 * is discarded. With out, stdout is captured and stderr is kept unless quiet. */
static int sw_run_bounded(const char *cwd, const char *const *args, int seconds, StrBuf *out, bool quiet) {
    sig_atomic_t initial_stop = sw_stop; /* Allow bounded cleanup after a stop. */
    if (initial_stop && !sw_keeper) return -1;
    int fd[2] = {-1, -1};
    if (out && pipe(fd)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        int nullfd = open("/dev/null", O_RDWR);
        if (nullfd < 0 || setpgid(0, 0) || setenv("GIT_TERMINAL_PROMPT", "0", 1)) _exit(126);
        if (dup2(nullfd, 0) < 0 || dup2(out ? fd[1] : nullfd, 1) < 0 ||
            ((!out || quiet) && dup2(nullfd, 2) < 0)) _exit(126);
        close(nullfd);
        if (out) {
            close(fd[0]);
            close(fd[1]);
        }
        sw_exec(cwd, args);
    }
    if (out) {
        close(fd[1]);
        if (pid > 0 && fcntl(fd[0], F_SETFL, O_NONBLOCK)) {
            kill(pid, SIGKILL);
            (void)sw_wait(pid);
            pid = -1;
        }
        if (pid < 0) close(fd[0]);
    }
    if (pid < 0) return -1;
    (void)setpgid(pid, pid);
    double deadline = sw_now() + seconds;
    int rc = -1;
    for (;;) {
        int status;
        if (out) sw_drain(fd[0], out);
        pid_t ended = waitpid(pid, &status, WNOHANG);
        if (ended == pid) {
            rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            break;
        }
        if (ended < 0 && errno != EINTR) break;
        if (sw_stop != initial_stop || sw_now() >= deadline) {
            kill(-pid, SIGKILL);
            (void)sw_wait(pid);
            break;
        }
        sw_pause(sw_keeper ? 20 : 100);
    }
    if (out) {
        sw_drain(fd[0], out);
        close(fd[0]);
    }
    return rc;
}

/* Compare the stored status with the record on the swarm branch's upstream.
 * Returns 1 when they match, 0 when the upstream differs or lacks the file,
 * and -1 when the branch has no upstream. */
static int sw_record_published(const Swarm *s, const Ticket *t, SwRecord *r) {
    memset(r, 0, sizeof(*r));
    const char *remote_key = sw_fmt("branch.%s.remote", s->branch), *merge_key = sw_fmt("branch.%s.merge", s->branch);
    const char *remote = sw_capture(s->root, SW_ARGS("git", "config", "--get", remote_key), true);
    const char *merge = sw_capture(s->root, SW_ARGS("git", "config", "--get", merge_key), true);
    const char *spec = sw_fmt("%s@{upstream}", s->branch);
    const char *ref = remote && merge && *remote && *merge
        ? sw_capture(s->root, SW_ARGS("git", "rev-parse", "--symbolic-full-name", spec), true) : NULL;
    const char *name = ref ? sw_capture(s->root, SW_ARGS("git", "rev-parse", "--abbrev-ref", spec), true) : NULL;
    if (!ref || !*ref || !name || !*name) return -1;
    copy_str(r->upstream, sizeof(r->upstream), name);
    if (strcmp(remote, ".") &&
        sw_run_bounded(s->root, SW_ARGS("git", "fetch", "--quiet", "--no-tags", remote, merge), 30, NULL, true))
        fprintf(stderr, "swarm: could not fetch %s; comparing with its last fetched state\n", name);
    const char *prefix = sw_capture(s->store, SW_ARGS("git", "rev-parse", "--show-prefix"), true);
    if (!prefix || !*prefix) prefix = sw_fmt("%s/", sw_basename(s->store));
    snprintf(r->path, sizeof(r->path), "%s%s.md", prefix, t->id);

    Ticket current;
    TicketStatus local = load_ticket_file(s->store, t->id, false, &current) ? current.status : STATUS_OPEN;
    bool blocked = sw_blocked(&current, t->assignment_id);
    ticket_free(&current);
    copy_str(r->local, sizeof(r->local), blocked ? "blocked handoff" : status_to_str(local));
    const char *content = sw_capture(s->root, SW_ARGS("git", "show", sw_fmt("%s:%s", ref, r->path)), true);
    Ticket published;
    ticket_init(&published);
    bool found = content && parse_ticket_content(content, t->id, false, &published);
    copy_str(r->remote, sizeof(r->remote), found ? status_to_str(published.status) : "missing");
    bool same = found && published.status == local && (!blocked || sw_blocked(&published, t->assignment_id));
    ticket_free(&published);
    return same;
}

typedef struct {
    bool known, idle;
    char agent[64], session[256];
} SwSession;

static void sw_session_state(const char *pane, SwSession *session) {
    SwAlloc *mark = sw_allocations;
    const char *reply = sw_herdr_io(NULL, SW_ARGS("pane", "get", pane), true);
    const char *info = sw_member(sw_member(reply, "result"), "pane");
    const char *state = sw_text(info, "agent_status");
    session->idle = state && (!strcmp(state, "idle") || !strcmp(state, "done"));
    const char *identity = sw_member(info, "agent_session");
    const char *agent = sw_text(identity, "agent"), *value = sw_text(identity, "value");
    if (agent && value && *value) {
        copy_str(session->agent, sizeof(session->agent), agent);
        copy_str(session->session, sizeof(session->session), value);
        session->known = true;
    }
    sw_clear(mark);
}

/* A desktop terminal reports its harness state through Herdr's core. */
static void sw_desktop_state(const char *terminal, SwSession *session) {
    SwAlloc *mark = sw_allocations;
    const char *info = sw_capture(NULL, SW_ARGS("hc", "get", terminal, "--json"), true);
    const char *state = sw_text(sw_member(info, "status"), "state");
    session->idle = state && (!strcmp(state, "idle") || !strcmp(state, "done"));
    sw_clear(mark);
}

static void sw_resume_hint(const SwSession *session) {
    if (!session->known) {
        fprintf(stderr, "swarm: Herdr did not report the session identity\n");
        return;
    }
    if (!strcmp(session->agent, "claude"))
        fprintf(stderr, "swarm: session claude %s | resume with: claude --resume %s\n", session->session,
                session->session);
    else if (!strcmp(session->agent, "codex"))
        fprintf(stderr, "swarm: session codex %s | resume with: codex resume %s\n", session->session,
                session->session);
    else
        fprintf(stderr, "swarm: session %s %s\n", session->agent, session->session);
}

/* Returns true when it detached and left the session open. */
static bool sw_finish(int fd, const Ticket *t, const SwWorker *w, const Swarm *s, const char *pane,
                      const char *terminal) {
    if (pane && !sw_herdr(NULL, SW_ARGS("pane", "release-agent", pane, "--source", "agenticket", "--agent",
                                        sw_basename(w->name))))
        fprintf(stderr, "swarm: could not return pane %s to Herdr's agent detection\n", pane);
    bool detached = false;
    /* The dispatcher no longer counts this worker, so its slot is already
     * taken over. The idle period leaves time to read or answer the session;
     * a prompt makes it work again and restarts the period. Focus is ignored:
     * a selected tab may only be on screen, as with a single worker. */
    double grace = sw_setting("AGENTICKET_SWARM_IDLE_GRACE", 600);
    double cap = sw_setting("AGENTICKET_SWARM_CLOSE_CAP", 1800);
    double interval = sw_setting("AGENTICKET_SWARM_POLL_INTERVAL", 2);
    fprintf(stderr, "swarm: %s left in_progress; closing the session after %.0fs idle (at most %.0fs)\n", t->id,
            grace, cap);
    double deadline = sw_now() + cap, idle = -1;
    SwSession session = {0};
    SwRecord record;
    int published = 2; /* Not checked yet. */
    bool reminded = false;
    for (;;) {
        int ready = sw_wait_pane(fd, (int)(interval * 1000));
        if (sw_stop) {
            (void)sw_close_pane(fd);
            return false;
        }
        if (ready != 0) {
            char result;
            if (ready > 0) (void)sw_transfer(fd, &result, 1, false);
            fprintf(stderr, "swarm: %s session ended\n", t->id);
            break;
        }
        double now = sw_now();
        if (now >= deadline) {
            char finish = 'F';
            detached = sw_transfer(fd, &finish, 1, true);
            fprintf(stderr, "swarm: %s session did not stay idle for %.0fs within %.0fs; freed the slot and left "
                    "the session open\n", t->id, grace, cap);
            break;
        }
        if (pane) sw_session_state(pane, &session);
        else sw_desktop_state(terminal, &session);
        if (!session.idle) {
            idle = -1;
            continue;
        }
        if (idle < 0) idle = now;
        if (now - idle < grace) continue;
        SwAlloc *mark = sw_allocations;
        published = sw_record_published(s, t, &record);
        if (sw_stop) {
            sw_clear(mark);
            (void)sw_close_pane(fd);
            return false;
        }
        if (!published && !reminded) {
            reminded = true;
            idle = -1;
            const char *text = sw_fmt("agenticket swarm: ticket %s is %s in the ticket store, but %s still records "
                                      "it as %s. Publish the ticket record now with 'agenticket publish %s --push', "
                                      "adding --author \"Name <email>\" if the project requires a Git identity, "
                                      "then stop.",
                                      t->id, record.local, record.upstream, record.remote, t->id);
            bool sent = pane ? sw_herdr(NULL, SW_ARGS("agent", "prompt", pane, text)) != NULL
                             : !sw_run_io(NULL, SW_ARGS("hc", "send", terminal, text), NULL, true);
            if (sent)
                fprintf(stderr, "swarm: %s record is %s on %s; asked the session to publish it\n", t->id,
                        record.remote, record.upstream);
            else
                fprintf(stderr, "swarm: could not send the publication reminder to %s\n", pane ? pane : terminal);
            sw_clear(mark);
            continue;
        }
        sw_clear(mark);
        char close_now = SW_CLOSE;
        if (sw_transfer(fd, &close_now, 1, true) && sw_readable(fd, 15000) > 0) {
            char result;
            (void)sw_transfer(fd, &result, 1, false);
        }
        fprintf(stderr, "swarm: %s session closed after %.0fs idle\n", t->id, grace);
        break;
    }
    if (sw_stop) return detached;
    if (published == 2) published = sw_record_published(s, t, &record);
    if (published < 0)
        fprintf(stderr, "swarm: branch %s has no upstream; skipped the ticket publication check\n", s->branch);
    else if (!published) {
        sw_unpublished = true;
        fprintf(stderr, "swarm: warning: ticket %s is %s in the ticket store, but %s still records it as %s; "
                "publish %s\n", t->id, record.local, record.upstream, record.remote, record.path);
    }
    if (pane) sw_resume_hint(&session);
    return detached;
}

static int sw_interactive(const Ticket *t, const SwWorker *w, Swarm *s, const char *const *args) {
    char dir[] = "/tmp/agenticket-pane-XXXXXX";
    if (!mkdtemp(dir)) { perror("swarm pane directory"); return 1; }
    char *path = sw_fmt("%s/control", dir);
    const char *desktop_terminal = NULL, *pane = NULL;
    int listener = sw_pane_socket(path, true);
    int fd = -1;
    if (listener >= 0) {
        if (!sw_stop && sw_open_worker(s, t, w, path, &desktop_terminal, &pane) &&
            sw_wait_pane(listener, 20000) > 0) {
            do { fd = accept(listener, NULL, NULL); } while (fd < 0 && errno == EINTR);
        }
        close(listener);
    }
    unlink(path);
    rmdir(dir);
    if (fd < 0) {
        if (desktop_terminal && *desktop_terminal)
            sw_run_bounded(NULL, SW_ARGS("hc", "kill", desktop_terminal), 2, NULL, true);
        fprintf(stderr, "swarm: could not start the interactive worker pane\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    StrBuf packet = {0};
    const char *fields[] = {s->store, getenv("PATH"), s->root, "", t->claim_token, s->cli,
                            "AGENTICKET_BASE", s->base, s->worktree};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        sb_append(&packet, fields[i]);
        sb_append_char(&packet, 0);
    }
    for (size_t i = 0; args[i]; i++) {
        sb_append(&packet, args[i]);
        sb_append_char(&packet, 0);
    }
    uint32_t length = (uint32_t)packet.len;
    bool ok = !sw_stop && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && length == packet.len &&
              sw_transfer(fd, &length, sizeof(length), true) && sw_transfer(fd, packet.data, length, true);
    sb_free(&packet);
    time_t renew = time(NULL) + 60;
    bool detached = false;
    int result = 1;
    while (ok) {
        int ready = sw_wait_pane(fd, 200);
        if (ready != 0) {
            char status;
            if (ready < 0 || !sw_transfer(fd, &status, 1, false) || status == '?') result = SW_UNCONFIRMED;
            else if (status == '0') result = 0;
            break;
        }
        if (sw_stop || !sw_renew(s, t, &renew)) {
            result = sw_close_pane(fd);
            break;
        }
        bool blocked;
        TicketStatus status = sw_assignment_status(s, t, &blocked);
        /* Idle and ordinary releases remain compatible with auto-resume. */
        if (blocked || !status_is_active(status)) {
            result = blocked || status == STATUS_DONE ? 0 : 1;
            if (pane || desktop_terminal) {
                detached = sw_finish(fd, t, w, s, pane, desktop_terminal);
                break;
            }
            /* The project may publish its ticket bookkeeping after done. Give
             * the slot back without interrupting the native terminal. */
            char finish = 'F';
            detached = sw_transfer(fd, &finish, 1, true);
            break;
        }
    }
    close(fd);
    /* Desktop-created tabs return to a shell when their command exits. */
    if (!detached && desktop_terminal)
        sw_run_bounded(NULL, SW_ARGS("hc", "kill", desktop_terminal), 2, NULL, true);
    if (result) fprintf(stderr, "swarm: interactive worker disconnected or exited unsuccessfully\n");
    return result;
}

/* Harness tools can leave the harness's process group and session (Claude
 * Code starts background shells with setsid), so closing a session ends the
 * whole process tree. On Linux the pane worker is a child subreaper: orphans
 * of the tree become its children and remain reachable. */
typedef struct {
    pid_t pid, ppid;
    unsigned long long start;
} SwProc;

#ifdef __linux__
static bool sw_proc(pid_t pid, SwProc *proc) {
    char path[64], buf[1024];
    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = 0;
    /* Fields after the parenthesized command: state (3), ppid (4) ... starttime (22). */
    char *p = strrchr(buf, ')');
    if (!p) return false;
    proc->pid = pid;
    for (int field = 3; field <= 22; field++) {
        while (*++p == ' ') {}
        if (!*p) return false;
        if (field == 3 && *p == 'Z') return false; /* Already ended. */
        if (field == 4) proc->ppid = (pid_t)strtol(p, NULL, 10);
        if (field == 22) proc->start = strtoull(p, NULL, 10);
        p = strchr(p, ' ');
        if (!p && field < 22) return false;
    }
    return true;
}
#endif

/* All live descendants of the root, collected before any of them is signalled. */
static size_t sw_descendants(pid_t root, SwProc **out) {
    *out = NULL;
    size_t count = 0;
#ifdef __linux__
    SwProc *all = NULL;
    size_t total = 0, capacity = 0;
    DIR *dir = opendir("/proc");
    struct dirent *entry;
    while (dir && (entry = readdir(dir))) {
        char *end;
        long pid = strtol(entry->d_name, &end, 10);
        if (*end || pid <= 0) continue;
        if (total == capacity) {
            capacity = capacity ? capacity * 2 : 256;
            SwProc *grown = realloc(all, capacity * sizeof(*all));
            if (!grown) break;
            all = grown;
        }
        if (sw_proc((pid_t)pid, &all[total])) total++;
    }
    if (dir) closedir(dir);
    /* Move each process whose parent is the root or already selected to the front. */
    for (bool added = true; added;) {
        added = false;
        for (size_t i = count; i < total; i++) {
            bool child = all[i].ppid == root;
            for (size_t j = 0; j < count && !child; j++) child = all[i].ppid == all[j].pid;
            if (!child) continue;
            SwProc tmp = all[count];
            all[count++] = all[i];
            all[i] = tmp;
            added = true;
        }
    }
    *out = all;
#else
    (void)root;
#endif
    return count;
}

static bool sw_still_running(const SwProc *proc) {
#ifdef __linux__
    SwProc now;
    return sw_proc(proc->pid, &now) && now.start == proc->start;
#else
    (void)proc;
    return false;
#endif
}

/* Reap every ended child. Returns true when the harness was among them. */
static bool sw_collect(pid_t harness, int *status) {
    bool ended = false;
    int st;
    pid_t pid;
    while ((pid = waitpid(-1, &st, WNOHANG)) > 0 || (pid < 0 && errno == EINTR))
        if (pid > 0 && pid == harness) {
            *status = st;
            ended = true;
        }
    return ended;
}

/* Terminate the harness (when still running), its process group and every
 * descendant of the pane worker. Survivors get SIGKILL after about 3 s. */
static bool sw_end_tree(pid_t harness, int *status) {
    SwProc *procs;
    size_t count = sw_descendants(getpid(), &procs);
    bool running = harness > 0;
    if (running) kill(-harness, SIGTERM);
    for (size_t i = 0; i < count; i++)
        if (sw_still_running(&procs[i])) kill(procs[i].pid, SIGTERM);
    for (int wait = 0; wait < 30; wait++) {
        if (sw_collect(running ? harness : 0, status)) running = false;
        bool left = running;
        for (size_t i = 0; i < count && !left; i++) left = sw_still_running(&procs[i]);
        if (!left) break;
        sw_pause(100);
    }
    if (harness > 0) kill(-harness, SIGKILL);
    for (size_t i = 0; i < count; i++)
        if (sw_still_running(&procs[i])) kill(procs[i].pid, SIGKILL);
    free(procs);
    /* Include children created during shutdown. Don't acknowledge a stop
     * while a tool might still be writing to the worker's checkout. */
    for (int wait = 0; wait < 10; wait++) {
        if (sw_collect(running ? harness : 0, status)) running = false;
        count = sw_descendants(getpid(), &procs);
        for (size_t i = 0; i < count; i++)
            if (sw_still_running(&procs[i])) kill(procs[i].pid, SIGKILL);
        free(procs);
        if (!running && !count) return true;
        sw_pause(100);
    }
    return false;
}

static volatile sig_atomic_t sw_pane_stopped;
static void sw_pane_stop(int sig) { sw_pane_stopped = sig; }

/* Only built-in Claude panes use the literal env prefix. Other harnesses
 * (including custom launchers called claude) have an absolute executable.
 * Accept the same packet from supervisors started before a CLI upgrade. */
static bool sw_claude_command(const char *root, const char *const *args, const char **out, char **temporary) {
    const char *dir = NULL, *home = NULL, *storage = NULL;
    const size_t prefix = sizeof(SW_CLAUDE_STORAGE "=") - 1;
    args++;
    while (*args && **args != '/') {
        if (!strncmp(*args, "CLAUDE_CONFIG_DIR=", 18)) dir = *args + 18;
        if (!strncmp(*args, SW_CLAUDE_STORAGE "=", prefix)) storage = *args + prefix;
        if (!strncmp(*args, "HOME=", 5)) home = *args + 5;
        args++;
    }
    if (!*args || strcmp(sw_basename(*args), "claude") || (!dir && !home)) return false;
    /* Older supervisors sent only the profile. Never inherit a different
     * account from the terminal server in that case. */
    if (!storage) storage = dir ? dir : "";
    size_t count = 0;
    while (args[count]) count++;
    bool full = count >= 3 && !strcmp(args[count - 2], "--dangerously-skip-permissions");
    const char *plugin = NULL;
    *temporary = mkdtemp(sw_fmt("/tmp/agenticket-claude-XXXXXX"));
    if (!*temporary || !sw_claude_pane(root, home, dir, full, *temporary, &plugin)) return false;
    if ((home && setenv("HOME", home, 1)) || setenv(SW_CLAUDE_STORAGE, storage, 1) ||
        setenv("CLAUDE_CONFIG_DIR", *temporary, 1) ||
        setenv("OMARCHY_AGENT_CLAUDE_HOME", *temporary, 1)) return false;
    *out++ = *args++;
    if (full) {
        /* Bypass alone still opens the disclaimer and exposes AskUserQuestion. */
        *out++ = "--settings";
        *out++ = sw_claude_settings;
        if (plugin) {
            *out++ = "--plugin-dir";
            *out++ = plugin;
        }
    }
    while (*args) *out++ = *args++;
    if (full) out[-1] = sw_unattended_prompt(out[-1]);
    *out = NULL;
    return true;
}

/* Explicitly acknowledge an aborted launch. A disconnect without a result
 * after dispatch can't tell the keeper whether a tool is still running. */
static int sw_no_harness(int fd) {
    char result = '1';
    signal(SIGPIPE, SIG_IGN);
    (void)sw_transfer(fd, &result, 1, true);
    close(fd);
    return 1;
}

static int sw_run_pane(const char *path, const char *desktop_agent, char **temporary) {
    if (!isatty(0) || !isatty(1) || !isatty(2)) {
        fprintf(stderr, "swarm: worker requires an interactive terminal\n");
        return 1;
    }
    int fd = sw_pane_socket(path, false);
    if (fd < 0) return 1;
    uint32_t length;
    long limit = sysconf(_SC_ARG_MAX);
    if (!sw_transfer(fd, &length, sizeof(length), false) || !length ||
        length > (limit > 0 ? limit : 2097152L)) return sw_no_harness(fd);
    char *packet = sw_keep(malloc(length));
    if (!sw_transfer(fd, packet, length, false) || packet[length-1]) return sw_no_harness(fd);
    const char *fields[36] = {0};
    size_t n = 0;
    for (size_t pos = 0; pos < length; pos += strlen(packet + pos) + 1) {
        if (n + 1 == sizeof(fields)/sizeof(fields[0])) return sw_no_harness(fd);
        fields[n++] = packet + pos;
    }
    if (n < 4 || setenv("AGENTICKET_DIR", fields[0], 1) || setenv("PATH", fields[1], 1))
        return sw_no_harness(fd);

    /* An already running supervisor can still send the original packet. */
    size_t command = 3;
    if (!fields[3][0]) {
        if (n < 7 || setenv("AGENTICKET_CLAIM_TOKEN", fields[4], 1) ||
            setenv("AGENTICKET_CLI", fields[5], 1)) return sw_no_harness(fd);
        command = 6;
        if (n >= 10 && !strcmp(fields[6], "AGENTICKET_BASE")) {
            if (setenv("AGENTICKET_BASE", fields[7], 1) ||
                setenv("AGENTICKET_WORKTREE", fields[8], 1)) return sw_no_harness(fd);
            command = 9;
        } else {
            unsetenv("AGENTICKET_BASE");
            unsetenv("AGENTICKET_WORKTREE");
        }
    }
    struct sigaction action = {0};
    action.sa_handler = sw_pane_stop;
    sigemptyset(&action.sa_mask);
    sigaction(SIGHUP, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    signal(SIGCHLD, SIG_DFL); /* An inherited SIG_IGN would discard the exit status. */
    const char *claude[sizeof(fields) / sizeof(fields[0]) + 4];
    const char *const *args = fields + command;
    if (!strcmp(args[0], "env")) {
        if (!sw_claude_command(fields[2], args, claude, temporary)) {
            fprintf(stderr, "swarm: could not prepare private Claude session\n");
            return sw_no_harness(fd);
        }
        args = claude;
    }
    if (sw_pane_stopped || sw_readable(fd, 0) != 0) return sw_no_harness(fd);
    if (desktop_agent) {
        /* Publish initial sidebar state. The harness can report its own next state. */
        if (strspn(desktop_agent, "abcdefghijklmnopqrstuvwxyz") != strlen(desktop_agent)) desktop_agent = "worker";
        fprintf(stdout, "\033]7501;state=working:app=%s\033\\", desktop_agent);
        fflush(stdout);
    }

#ifdef __linux__
    (void)prctl(PR_SET_CHILD_SUBREAPER, 1);
#endif
    /* Put the harness (including its tools) in the foreground. Keystrokes,
     * resizes and Ctrl-C then have their normal native-terminal semantics. */
    pid_t pid = fork();
    if (pid == 0) {
        close(fd);
        signal(SIGHUP, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGTTOU, SIG_IGN);
        if (setpgid(0, 0) || tcsetpgrp(STDIN_FILENO, getpid())) { perror("swarm foreground"); _exit(1); }
        signal(SIGTTOU, SIG_DFL);
        sw_exec(fields[2], args);
    }
    if (pid < 0) return sw_no_harness(fd);
    (void)setpgid(pid, pid);
    signal(SIGPIPE, SIG_IGN);
    int status = 0;
    char result = '1';
    for (;;) {
        if (sw_collect(pid, &status)) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) result = '0';
            /* End tools the harness left behind. */
            if (!sw_end_tree(0, &status)) result = '?';
            break;
        }
        int ready = sw_readable(fd, 200);
        if (!ready && !sw_pane_stopped) continue;
        char stop;
        if (ready > 0 && sw_transfer(fd, &stop, 1, false)) {
            if (stop == 'F') {
                /* The slot is free; the session stays until the harness exits. */
                close(fd);
                while (!sw_collect(pid, &status)) sw_pause(200);
                sw_end_tree(0, &status);
                return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            }
            if (stop == 'D' || stop == SW_CLOSE) result = '0';
        }
        if (!sw_end_tree(pid, &status)) result = '?';
        break;
    }
    kill(-pid, SIGKILL);
    sw_transfer(fd, &result, 1, true);
    close(fd);
    return result == '0' ? 0 : 1;
}


static int sw_pane_worker(const char *path, const char *desktop_agent) {
    char *temporary = NULL;
    int result = sw_run_pane(path, desktop_agent, &temporary);
    if (temporary && SW_RUN(NULL, "/bin/rm", "-rf", "--", temporary))
        fprintf(stderr, "swarm: could not remove private Claude session %s\n", temporary);
    return result;
}

static const char *sw_space_name(const Swarm *s, const char *run_id) {
    StrBuf label = {0};
    setlocale(LC_CTYPE, "");
    sb_append(&label, sw_fmt("%d ", s->limit));
    for (size_t i = 0; i < s->nworkers; i++) {
        const char *title = s->workers[i].harness_title;
        size_t j = 0;
        while (j < i && strcmp(s->workers[j].harness_title, title)) j++;
        if (j < i) continue;
        if (i) sb_append_char(&label, '-');
        sw_clip(&label, title, INT_MAX);
    }
    if (s->queue == QUEUE_ISOLATED) sb_append(&label, " isolated tests");
    else if (s->queue == QUEUE_TEST) sb_append(&label, " tests");
    sb_append(&label, sw_fmt(" · %.6s · ", run_id));
    sw_clip(&label, sw_basename(s->root), INT_MAX);
    return sw_keep(label.data);
}

static int sw_terminal(Swarm *s, int argc, char **argv) {
    bool tmux = !strcmp(s->backend, "tmux");
    const char *context = getenv(tmux ? "TMUX" : "HERDR_ENV");
    bool inside = context && (tmux ? *context != 0 : !strcmp(context, "1"));
    bool desktop = !strcmp(s->backend, "herdr-desktop");
    if (desktop && (!sw_executable("herdr-app") || !sw_executable("hc"))) {
        fprintf(stderr, "swarm: --herdr-desktop requires herdr-app and hc on PATH\n");
        return 1;
    }
    if (!desktop && (!sw_executable(s->backend) || (!inside && !(isatty(0) && isatty(1))))) {
        fprintf(stderr,
                "swarm: %s requires its executable and an interactive terminal; use --plain to run here\n",
                s->backend);
        return 1;
    }
    char cwd[MAX_PATH_BUF], name[24] = "swarm-";
    if (!getcwd(cwd, sizeof(cwd))) {
        perror("swarm cwd");
        return 1;
    }
    random_hex(name + 6, 10);
    char script[] = "/tmp/agenticket-launch-XXXXXX";
    int fd = mkstemp(script);
    if (fd < 0) {
        perror("swarm launcher");
        return 1;
    }
    FILE *file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(script);
        return 1;
    }
    const char *path = getenv("PATH");
    StrBuf cmd = {0};
    sb_append(&cmd, "rm -f -- \"$0\"\ncd");
    sw_quote(&cmd, cwd);
    sb_append(&cmd, " || exit 1\nexec");
    sw_quote(&cmd, "env");
    for (size_t i = 0; s->claude_env[i]; i++) sw_quote(&cmd, s->claude_env[i]);
    const char *prefix[] = {sw_fmt("PATH=%s", path ? path : "/bin:/usr/bin"),
                            sw_fmt("AGENTICKET_DIR=%s", s->store), NULL};
    for (size_t i = 0; prefix[i]; i++) sw_quote(&cmd, prefix[i]);
    const char *settings[] = {"AGENTICKET_SWARM_IDLE_GRACE", "AGENTICKET_SWARM_CLOSE_CAP",
                              "AGENTICKET_SWARM_POLL_INTERVAL"};
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
        const char *value = getenv(settings[i]);
        if (value && *value) sw_quote(&cmd, sw_fmt("%s=%s", settings[i], value));
    }
    const char *app_home = getenv("HERDR_APP_HOME");
    if (desktop && app_home && *app_home) sw_quote(&cmd, sw_fmt("HERDR_APP_HOME=%s", app_home));
    sw_quote(&cmd, s->cli);
    sw_quote(&cmd, "swarm");
    for (int i = 0; i < argc; i++)
        sw_quote(&cmd, argv[i]);
    sw_quote(&cmd, "--supervise");
    sw_quote(&cmd, s->backend);
    sb_append_char(&cmd, '\n');
    bool ok = fwrite(cmd.data, 1, cmd.len, file) == cmd.len;
    if (fclose(file)) ok = false;
    sb_free(&cmd);
    if (!ok) {
        perror(script);
        unlink(script);
        return 1;
    }

    if (desktop) {
        if (sw_desktop_ready() &&
            sw_desktop_create(SW_ARGS("herdr-app", "do", "space.new", "--name", sw_space_name(s, name + 6),
                    "--folder", s->root, "--tab", "Supervisor", "--argv", sw_json_argv(SW_ARGS("/bin/sh", script)))))
            return 0;
        unlink(script);
        return 1;
    }
    if (tmux) {
        if (inside) {
            if (!SW_RUN(NULL, "tmux", "new-session", "-d", "-s", name, "-n", "Supervisor", "-c", s->root,
                        "/bin/sh", script))
                return SW_RUN(NULL, "tmux", "switch-client", "-t", name);
        } else {
            pid_t pid = fork();
            if (!pid)
                sw_exec(NULL, SW_ARGS("tmux", "new-session", "-s", name, "-n", "Supervisor", "-c", s->root,
                                      "/bin/sh", script));
            int rc = pid < 0 ? 1 : sw_wait(pid);
            unlink(script);
            return rc;
        }
    } else {
        const char *session = inside ? NULL : name;
        pid_t server = -1;
        if (!inside) {
            server = fork();
            if (!server) {
                int nullfd = open("/dev/null", O_RDWR);
                if (nullfd < 0 || setsid() < 0) _exit(1);
                for (int i = 0; i < 3; i++)
                    if (dup2(nullfd, i) < 0) _exit(1);
                close(nullfd);
                sw_exec(s->root, SW_ARGS("herdr", "--session", name, "server"));
            }
            ok = false;
            for (int attempt = 0; server > 0 && attempt < 100; attempt++) {
                if (waitpid(server, NULL, WNOHANG) == server) {
                    server = -1;
                    break;
                }
                if (sw_herdr(session, SW_ARGS("workspace", "list"))) {
                    ok = true;
                    break;
                }
                sw_pause(100);
            }
        }
        const char *workspace =
            ok ? sw_herdr(session, SW_ARGS("workspace", "create", "--cwd", s->root, "--label",
                                           sw_space_name(s, name + 6), "--focus"))
               : NULL;
        char *tab = sw_herdr_id(workspace, "tab", "tab_id");
        char *pane = sw_herdr_id(workspace, "root_pane", "pane_id");
        if (tab && pane && sw_herdr(session, SW_ARGS("tab", "rename", tab, "Supervisor")) &&
            sw_herdr(session, SW_ARGS("pane", "run", pane, sw_command(SW_ARGS("/bin/sh", script))))) {
            if (inside) return 0;
            fprintf(stderr, "swarm: reattach with: herdr --session %s\n", name);
            execvp("herdr", (char *const[]){"herdr", "--session", name, NULL});
            perror("herdr");
            return 1;
        }
        if (server > 0) {
            kill(server, SIGTERM);
            sw_wait(server);
        }
    }
    unlink(script);
    fprintf(stderr, "swarm: failed to open the %s supervisor\n", s->backend);
    return 1;
}

static void sw_event(Swarm *s, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (s->dashboard) vsnprintf(s->notice, sizeof(s->notice), fmt, ap);
    else {
        fputs("swarm: ", stderr);
        vfprintf(stderr, fmt, ap);
        fputc('\n', stderr);
    }
    va_end(ap);
}

static bool sw_launch(Swarm *s, const Ticket *t, const SwWorker *w, SwJob *job) {
    if (!s->run_dir[0]) {
        const char *tmp = getenv("TMPDIR");
        int n = snprintf(s->run_dir, sizeof(s->run_dir), "%s/agenticket-swarm-XXXXXX", tmp && *tmp == '/' ? tmp : "/tmp");
        if (n < 0 || (size_t)n >= sizeof(s->run_dir) || !mkdtemp(s->run_dir)) {
            s->run_dir[0] = 0;
            perror("swarm work directory");
            return false;
        }
        if (!s->dashboard) sw_event(s, "worker logs in %s", s->run_dir);
    }
    const char *log = sw_fmt("%s/%s.log", s->run_dir, t->id);
    int fd = open(log, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0 && errno == EEXIST) {
        /* An earlier assignment can have handed off to a prerequisite. */
        log = sw_fmt("%s/%s-%s.log", s->run_dir, t->id, t->assignment_id);
        fd = open(log, O_WRONLY | O_CREAT | O_EXCL, 0600);
    }
    if (fd < 0) {
        perror(log);
        return false;
    }
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGUSR1);
    sigprocmask(SIG_BLOCK, &mask, &old);
    pid_t pid = sw_stop ? -1 : fork();
    if (pid == 0) {
        if (setsid() < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) _exit(1);
        close(fd);
        int nullfd = open("/dev/null", O_RDONLY);
        if (nullfd < 0 || dup2(nullfd, 0) < 0) _exit(1);
        close(nullfd);
        sw_keeper = true;
        /* Discard terminal signals received before setsid, including Ctrl-C.
         * Only a targeted cancellation must survive the launch window. */
        signal(SIGINT, SIG_IGN);
        signal(SIGHUP, SIG_IGN);
        signal(SIGTERM, SIG_IGN);
        signal(SIGUSR1, sw_interrupt);
        sigdelset(&old, SIGUSR1);
        sigprocmask(SIG_SETMASK, &old, NULL);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGHUP, sw_interrupt);
        signal(SIGTERM, sw_interrupt);
        fprintf(stderr, "swarm: %s | %s | %s\n", t->id, w->label, s->root);
        /* A suggestion only. The worker must check for a handoff first. */
        const char *home = getenv("HOME");
        char suffix[9];
        random_hex(suffix, 8);
        s->worktree = sw_fmt("%s/%s/%s/%s-%s", home && *home == '/' ? home : s->run_dir,
                             ".worktrees", sw_basename(s->root), t->id, suffix);
        if (sw_harness(t, w, s) == SW_UNCONFIRMED) {
            fprintf(stderr, "swarm: could not confirm worker shutdown for %s\n", t->id);
            _exit(SW_UNCONFIRMED);
        }
        bool blocked;
        TicketStatus status = sw_assignment_status(s, t, &blocked);
        if (blocked) {
            fprintf(stderr, "swarm: %s handed off with a blocker\n", t->id);
            _exit(4);
        }
        bool ok = status == STATUS_DONE;
        if (status == STATUS_IN_PROGRESS) _exit(sw_return(s, job, log));
        fprintf(stderr, "swarm: %s %s\n", t->id, ok ? "completed" : "stopped");
        _exit(!ok ? 1 : sw_unpublished ? 3 : 0);
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
    close(fd);
    if (pid < 0) {
        if (!sw_stop) perror("swarm fork");
        return false;
    }
    job->pid = pid;
    job->label = w->display;
    copy_str(job->title, sizeof(job->title), t->title);
    job->claimed_at = t->claimed_at;
    job->prerequisites = t->deps.count;
    if (!s->dashboard) sw_event(s, "%s assigned to %s | %s | log %s", t->id, w->label, t->title, log);
    return true;
}

static const SwJob *sw_find_job(const SwJob *list, const char *id) {
    for (; list; list = list->next)
        if (!strcmp(list->id, id)) return list;
    return NULL;
}

static bool sw_reap(Swarm *s) {
    bool ended = false;
    SwJob **link = &s->jobs;
    while (*link) {
        SwJob *job = *link;
        int status = 0;
        pid_t pid = waitpid(job->pid, &status, WNOHANG);
        if (!pid || (pid < 0 && errno == EINTR)) {
            link = &job->next;
            continue;
        }
        ended = true;
        s->active--;
        *link = job->next;
        /* An uncatchable signal to the keeper itself gives no evidence that
         * its tools stopped. An ordinary worker crash is handled by the keeper. */
        int code = pid > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : SW_UNCONFIRMED;
        if (code == 1) code = sw_return(s, job, NULL); /* Failure before harness setup. */
        if (code == SW_UNCONFIRMED)
            fprintf(stderr, "swarm: check %s before resuming, shutdown or ticket return unconfirmed\n", job->id);
        if (s->cancel) {
            if (code == SW_RETURNED) fprintf(stderr, "swarm: %s returned\n", job->id);
            free(job);
            continue;
        }
        /* Exit status 3: completed, but the ticket record is not on the upstream. */
        bool unpublished = code == 3;
        if (code == 4) {
            /* A newly linked prerequisite can make this ticket ready again.
             * Otherwise leave it for review instead of immediately looping. */
            Ticket current;
            bool retry = false;
            if (load_ticket_file(s->store, job->id, false, &current)) {
                resolve_dependencies(s->store, &current, time(NULL), NULL, 0);
                /* The dependency may have closed during Herdr's idle grace. */
                retry = current.deps.count > job->prerequisites || !dependencies_done(&current);
            }
            ticket_free(&current);
            sw_event(s, "%s handed off | %s", job->id, retry ? "recheck dependencies" : "review blocker");
            if (retry) free(job);
            else {
                job->next = s->skipped;
                s->skipped = job;
            }
            continue;
        }
        if (code && !unpublished) {
            s->failures++;
            if (s->dashboard) sw_event(s, "Failed: %s", job->id);
            else sw_event(s, "%s failed; see %s/%s.log", job->id, s->run_dir, job->id);
            job->next = s->skipped;
            s->skipped = job;
            s->failed = true;
        } else {
            s->completed++;
            if (unpublished && s->dashboard) sw_event(s, "Not published: %s ticket record", job->id);
            else if (unpublished)
                sw_event(s, "warning: %s completed, but its ticket record is not published upstream; see %s/%s.log",
                         job->id, s->run_dir, job->id);
            else if (!s->dashboard) sw_event(s, "%s completed | checking for the next eligible ticket", job->id);
            free(job);
        }
    }
    return ended;
}

/* Only an explicit final handoff frees a live worker's open ticket. */
static TicketStatus sw_job_status(const SwJob *job, const Ticket *list, size_t count, bool *blocked) {
    const Ticket *t = ticket_by_id(list, count, job->id);
    *blocked = t && sw_blocked(t, job->assignment_id);
    return t ? ticket_effective_status(t) : STATUS_OPEN;
}

static int sw_working(const Swarm *s, const Ticket *list, size_t count) {
    int busy = 0;
    for (const SwJob *job = s->jobs; job; job = job->next) {
        bool blocked;
        if (status_is_active(sw_job_status(job, list, count, &blocked)) && !blocked) busy++;
    }
    return busy;
}

static bool sw_queued(const Swarm *s, const Ticket *t) {
    return ticket_queue(t) == s->queue && ticket_effective_status(t) == STATUS_OPEN &&
           !sw_find_job(s->jobs, t->id);
}

static bool sw_snapshot(const Swarm *s, Ticket **list, size_t *count, time_t now) {
    if (!load_all_tickets(s->store, false, list, count) && errno != ENOENT) {
        perror(s->store);
        return false;
    }
    char host[MAX_SMALL_LEN];
    get_local_host_id(host, sizeof(host));
    for (size_t i = 0; i < *count; i++)
        ticket_eval_lease(&(*list)[i], now, host);
    if (*count) qsort(*list, *count, sizeof(Ticket), compare_tickets_priority);
    return true;
}

typedef struct {
    int ready[QUEUE_ISOLATED + 1];
    int blocked, review, held;
    const Ticket **items;
    size_t selected, total;
    const char *cause;
} SwQueue;

/* Walk the unfinished graph once, including across queues. A shared
 * prerequisite needs one explanation even when many tickets lead to it. */
static void sw_trace(SwQueue *q, const Ticket *list, size_t count) {
    bool *seen = sw_keep(calloc(count, sizeof(*seen)));
    for (size_t i = 0; i < q->selected; i++) seen[q->items[i] - list] = true;
    Dependencies roots = {0};
    for (size_t i = 0; i < q->total; i++) {
        const Ticket *t = q->items[i];
        if (ticket_effective_status(t) != STATUS_OPEN) continue;
        for (size_t j = 0; j < t->deps.count; j++) {
            const Dependency *d = &t->deps.items[j];
            if (!strcmp(d->status, "done")) continue;
            const Ticket *dep = ticket_by_id(list, count, d->id);
            if (dep && ticket_effective_status(dep) == STATUS_OPEN && !dependencies_done(dep)) {
                if (!seen[dep - list]) {
                    q->items[q->total++] = dep;
                    seen[dep - list] = true;
                }
            } else if (!add_dependency(&roots, d->id, strlen(d->id))) {
                perror("swarm prerequisites");
                exit(1);
            }
        }
    }
    if (roots.count) {
        StrBuf cause = {0};
        sb_append(&cause, roots.count == 1 && q->blocked > 1 ?
                  sw_fmt("All %d blocked tickets depend on ", q->blocked) : "Waiting on ");
        for (size_t i = 0; i < roots.count; i++) {
            if (i) sb_append(&cause, ", ");
            sb_append(&cause, roots.items[i].id);
        }
        q->cause = sw_keep(cause.data);
    } else q->cause = "No reachable prerequisite can run. Check the dependency graph for cycles.";
    free(roots.items);
}

/* Describe the store after local claims, including work routed to other swarms.
 * A live pane and a ticket set aside for review are not dispatch candidates. */
static SwQueue sw_summary(const Swarm *s, Ticket *list, size_t count, time_t now) {
    SwQueue q = {0};
    if (count) q.items = sw_keep(calloc(count, sizeof(*q.items)));
    for (size_t i = 0; i < count; i++) {
        Ticket *t = &list[i];
        TicketStatus status = ticket_effective_status(t);
        if (!status_is_active(status)) continue;
        if (status == STATUS_OPEN) resolve_dependencies(s->store, t, now, list, count);
        /* A blocked handoff frees its slot while Herdr keeps the pane open.
         * Surface its dependencies immediately, without dispatching it twice. */
        const SwJob *job = sw_find_job(s->jobs, t->id);
        if (job && (!sw_blocked(t, job->assignment_id) || dependencies_done(t))) continue;
        WorkerQueue queue = ticket_queue(t);
        if (queue == s->queue) q.items[q.selected++] = t;
        if (status == STATUS_IN_PROGRESS) {
            if (queue == s->queue) q.held++;
        } else if (sw_find_job(s->skipped, t->id)) {
            if (queue == s->queue) q.review++;
        } else if (ticket_is_available(t)) q.ready[queue]++;
        else if (queue == s->queue) q.blocked++;
    }
    q.total = q.selected;
    if (q.blocked) sw_trace(&q, list, count);
    return q;
}

static const char *sw_queue_name(WorkerQueue queue) {
    return queue == QUEUE_CODE ? "coding" : queue == QUEUE_TEST ? "ordinary tests" : "isolated tests";
}

static const char *sw_elsewhere(const Swarm *s, const SwQueue *q) {
    const char *other = "";
    for (WorkerQueue queue = QUEUE_CODE; queue <= QUEUE_ISOLATED; queue++) {
        if (queue == s->queue || !q->ready[queue]) continue;
        other = sw_fmt("%s%s%d %s%s", other, *other ? ", " : "Ready elsewhere   ",
                       q->ready[queue], sw_queue_name(queue),
                       queue == QUEUE_ISOLATED ? " (dedicated runner)" : "");
    }
    return other;
}

static const char *sw_details_command(const Swarm *s) {
    return s->queue == QUEUE_CODE ? "agenticket swarm --explain" :
           s->queue == QUEUE_TEST ? "agenticket swarm --explain --test" :
                                    "agenticket swarm --explain --test --isolated";
}

/* The dependency status cached before a claim can still say open. Look up
 * the current owner in the same scan, never in another copy of the store. */
static const char *sw_condition(const Swarm *s, const Ticket *t) {
    if (!t) return "missing";
    if (t->status == STATUS_CANCELLED) return "cancelled";
    if (ticket_effective_status(t) == STATUS_IN_PROGRESS)
        return sw_fmt("in progress by %s", *t->claimed_by ? t->claimed_by : "unknown");
    const SwJob *job = sw_find_job(s->jobs, t->id);
    if (job && !sw_blocked(t, job->assignment_id)) return "waiting in this swarm";
    if (sw_find_job(s->skipped, t->id))
        return !strcmp(t->handoff_reason, "blocked") ? "review blocked handoff" : "review worker failure";
    if (!dependencies_done(t)) return "blocked, unclaimed";
    return t->lease_expired ? "ready, expired claim" : "ready, unclaimed";
}

static const char *sw_prerequisite(const Swarm *s, const Dependency *d, const Ticket *dep) {
    if (!dep) return sw_fmt("    -> %s  missing", d->id);
    return sw_fmt("    -> %s  %s  %s  %s", d->id, sw_queue_name(ticket_queue(dep)),
                  sw_condition(s, dep), dep->title);
}

static void sw_capacity(Swarm *s, int busy) {
    if (s->busy == busy) return;
    s->busy = busy;
    if (s->dashboard) return;
    fprintf(stderr, "swarm: %d in progress | %d of %d slots free\n", busy,
            busy < s->limit ? s->limit - busy : 0, s->limit);
}

/* Clip by terminal cells. A title can contain wide characters, combining marks,
 * or control bytes; only the renderer may emit terminal control sequences. */
static int sw_clip(StrBuf *out, const char *text, int width) {
    mbstate_t state = {0};
    int used = 0, prefix_cells = 0;
    size_t prefix_end = out->len;
    while (*text) {
        wchar_t wc;
        size_t n = mbrtowc(&wc, text, MB_CUR_MAX, &state);
        int cells = -1;
        if (n == (size_t)-1 || n == (size_t)-2) {
            memset(&state, 0, sizeof(state));
            n = 1;
        } else {
            cells = wcwidth(wc);
        }
        bool printable = cells >= 0;
        if (!printable) cells = 1;
        if (used + cells > width) {
            if (!width) return 0;
            out->len = prefix_end;
            sb_append(out, MB_CUR_MAX > 1 ? "…" : "~");
            return prefix_cells + 1;
        }
        if (printable) sb_append_mem(out, text, n);
        else sb_append_char(out, '?');
        used += cells;
        if (used < width) {
            prefix_cells = used;
            prefix_end = out->len;
        }
        text += n;
    }
    return used;
}

static void sw_report_line(StrBuf *out, const char *line) {
    sw_clip(out, line, INT_MAX);
    sb_append_char(out, '\n');
}

/* Keep arbitrary notes, claim tokens and host IDs out of the report. */
static void sw_reasons(const Swarm *s, const SwQueue *q, const Ticket *list, size_t count, StrBuf *out) {
    sw_report_line(out, sw_fmt("%s   %d ready   %d blocked   %d claimed%s", sw_queue_name(s->queue),
                   q->ready[s->queue], q->blocked, q->held, q->review ? sw_fmt("   %d for review", q->review) : ""));
    if (q->cause) sw_report_line(out, q->cause);
    for (size_t i = 0; i < q->total; i++) {
        const Ticket *t = q->items[i];
        if (i == q->selected) sw_report_line(out, "Further prerequisites");
        const char *handoff = ticket_effective_status(t) == STATUS_OPEN && *t->handoff_by ?
                              sw_fmt("  (handed off by %s)", t->handoff_by) : "";
        sw_report_line(out, sw_fmt("  %s  %s%s  %s", t->id, sw_condition(s, t), handoff, t->title));
        if (ticket_effective_status(t) != STATUS_OPEN) continue;
        for (size_t j = 0; j < t->deps.count; j++) {
            const Dependency *d = &t->deps.items[j];
            if (!strcmp(d->status, "done")) continue;
            const Ticket *dep = ticket_by_id(list, count, d->id);
            const char *line = sw_prerequisite(s, d, dep);
            if (dep && *dep->created_by) line = sw_fmt("%s  (filed by %s)", line, dep->created_by);
            sw_report_line(out, line);
        }
    }
    const char *other = sw_elsewhere(s, q);
    if (*other) sw_report_line(out, other);
}

static void sw_refuse_start(const Swarm *s, const SwQueue *q, const Ticket *list, size_t count) {
    const char *why = q->blocked ? "No ticket is ready. Finish the prerequisites below." :
                      q->held ? "Other workers have claimed every ticket." :
                                "No open tickets in this queue.";
    fprintf(stderr, "swarm: cannot start %s. %s\n", sw_queue_name(s->queue), why);
    StrBuf report = {0};
    sw_reasons(s, q, list, count, &report);
    fputs(report.data, stderr);
    sb_free(&report);
}

/* Check before resolving harnesses, creating a terminal or starting a keeper.
 * The launch snapshot is advisory. Dispatch still checks every claim under lock. */
static int sw_inspect_queue(const Swarm *s) {
    Ticket *list = NULL;
    size_t count = 0;
    time_t now = time(NULL);
    if (!sw_snapshot(s, &list, &count, now)) return 1;
    SwQueue q = sw_summary(s, list, count, now);
    bool refuse = !s->explain && !q.ready[s->queue];
    if (s->explain) {
        StrBuf report = {0};
        sw_reasons(s, &q, list, count, &report);
        fputs(report.data, stdout);
        sb_free(&report);
    } else if (refuse) {
        if (s->retry) fprintf(stderr, "swarm: %s\n", s->sync);
        sw_refuse_start(s, &q, list, count);
    }
    for (size_t i = 0; i < count; i++) ticket_free(&list[i]);
    free(list);
    return refuse ? 1 : 0;
}

static void sw_plain_wait(Swarm *s, const SwQueue *q, const Ticket *list, size_t count) {
    StrBuf report = {0};
    if (s->busy >= s->limit) {
        if (!s->once) sw_report_line(&report, "swarm: All slots are in use. Waiting...");
    } else if (s->once || q->blocked || q->review || q->held || q->ready[s->queue] || *sw_elsewhere(s, q)) {
        if (q->blocked) sw_report_line(&report, "swarm: Open tickets are waiting for prerequisites.");
        sw_reasons(s, q, list, count, &report);
    } else {
        sw_report_line(&report, s->queue == QUEUE_CODE ? "swarm: No open tickets. Waiting..." :
                                                      "swarm: No open test tickets. Waiting...");
    }
    if (report.len && (!s->waiting.data || strcmp(s->waiting.data, report.data)))
        fputs(report.data, stderr);
    sb_free(&s->waiting);
    s->waiting = report;
}

typedef struct {
    StrBuf output;
    int width, height, rows;
    bool color;
} SwScreen;

static void sw_line(SwScreen *screen, const char *text, const char *style) {
    if (screen->rows >= screen->height) return;
    if (screen->rows++) sb_append(&screen->output, "\r\n");
    if (style) sb_append(&screen->output, style);
    sw_clip(&screen->output, text, screen->width);
    if (style) sb_append(&screen->output, "\033[0m");
    sb_append(&screen->output, "\033[K");
}

/* Keep task names aligned between sections and leave the right hand side of a
 * wide terminal empty instead of stretching two short labels across it. */
static void sw_task_row(SwScreen *screen, int title_width, const char *title,
                        const char *detail, const char *style) {
    if (screen->rows >= screen->height) return;
    if (screen->rows++) sb_append(&screen->output, "\r\n");
    int indent = screen->width >= 42 ? 2 : 0;
    if (indent) sb_append(&screen->output, "  ");
    int used = sw_clip(&screen->output, title, title_width);
    int detail_width = screen->width - indent - title_width - 2;
    if (detail_width > 0) {
        while (used++ < title_width + 2) sb_append_char(&screen->output, ' ');
        if (style) sb_append(&screen->output, style);
        sw_clip(&screen->output, detail, detail_width);
        if (style) sb_append(&screen->output, "\033[0m");
    }
    sb_append(&screen->output, "\033[K");
}

static const char *sw_controls(const Swarm *s, int width) {
    if (!s->keyboard) return "Ctrl-C stops dispatch";
    return width >= 58 ? "Ctrl-C stops dispatch  Ctrl-K cancels this swarm's workers"
                       : "Ctrl-C drain  Ctrl-K cancel";
}

static void sw_blocked_row(SwScreen *screen, const Swarm *s, const Ticket *t, const Ticket *list,
                           size_t count, int title_width, int *extra) {
    const Dependency *first = NULL;
    size_t pending = 0;
    for (size_t i = 0; i < t->deps.count; i++) {
        const Dependency *d = &t->deps.items[i];
        if (!strcmp(d->status, "done")) continue;
        if (!first) first = d;
        pending++;
    }
    if (!first) return;
    const char *color = screen->color ? "\033[33m" : NULL;
    if (pending <= (size_t)*extra) {
        sw_task_row(screen, title_width, t->title, sw_fmt("Blocked  %s%s", t->id,
                    *t->handoff_by ? sw_fmt("  from %s", t->handoff_by) : ""), color);
        for (size_t i = 0; i < t->deps.count; i++) {
            const Dependency *d = &t->deps.items[i];
            if (!strcmp(d->status, "done")) continue;
            sw_line(screen, sw_prerequisite(s, d, ticket_by_id(list, count, d->id)), NULL);
            (*extra)--;
        }
        return;
    }
    /* A short screen must still identify the first blocker. */
    const Ticket *dep = ticket_by_id(list, count, first->id);
    const char *detail = sw_fmt("Blocked by %s%s  %s%s", first->id,
                         pending > 1 ? sw_fmt(" +%zu", pending - 1) : "",
                         dep ? sw_fmt("%s  ", sw_queue_name(ticket_queue(dep))) : "", sw_condition(s, dep));
    int available = screen->width - (screen->width >= 42 ? 4 : 2);
    int width = available - (screen->width >= 58 ? 40 : 23);
    if (width < 4) sw_line(screen, detail, color);
    else sw_task_row(screen, width < title_width ? width : title_width, t->title, detail, color);
}

static void sw_dashboard(Swarm *s, const SwQueue *q, const Ticket *list, size_t count, time_t now) {
    struct winsize size = {0};
    ioctl(STDERR_FILENO, TIOCGWINSZ, &size);
    SwScreen screen = {.width = size.ws_col ? size.ws_col : 80, .height = size.ws_row ? size.ws_row : 24,
                       .color = !getenv("NO_COLOR")};
    if (screen.width > 1) screen.width--; /* Avoid terminal autowrap at the last column. */
    int running = s->active, queued = q->ready[s->queue] + q->review + q->blocked, title_width = 0;
    int max_title = screen.width >= 42 ? screen.width - 24 : screen.width * 2 / 3;
    if (max_title > 56) max_title = 56;
    StrBuf measure = {0};
    for (size_t i = 0; i < q->selected; i++) {
        const Ticket *t = q->items[i];
        if (ticket_effective_status(t) != STATUS_OPEN) continue;
        measure.len = 0;
        int n = sw_clip(&measure, t->title, max_title);
        if (n > title_width) title_width = n;
    }
    for (SwJob *job = s->jobs; job; job = job->next) {
        measure.len = 0;
        int n = sw_clip(&measure, job->title, max_title);
        if (n > title_width) title_width = n;
    }
    sb_free(&measure);
    sb_append(&screen.output, "\033[H");
    const char *title = s->queue == QUEUE_ISOLATED ? "Isolated test swarm" :
                        s->queue == QUEUE_TEST ? "Test swarm" : "Swarm";
    sw_line(&screen, sw_fmt("%s  /  %s%s%s", title, *s->branch ? s->branch : "detached HEAD",
            s->completed ? sw_fmt("    %zu done", s->completed) : "",
            s->failures ? sw_fmt("    %zu failed", s->failures) : ""), "\033[1m");

    sw_line(&screen, s->sync, NULL);
    bool roomy = screen.height >= 14;
    const char *heading = screen.color ? "\033[1;36m" : "\033[1m";
    int fixed = 3 + !!s->notice[0] + (roomy ? 2 : 0);
    if (running) fixed++;
    if (queued) fixed++;
    if (roomy && running && queued) fixed++;
    const char *other = s->busy < s->limit && !q->ready[s->queue] ? sw_elsewhere(s, q) : "";
    bool details = roomy && (q->blocked || q->review || q->held);
    if (details) fixed++;
    bool stalled = q->cause && !q->ready[s->queue] && !s->busy && screen.height > fixed + 1;
    if (stalled) fixed++;
    if (*other && screen.height > fixed + 2) fixed++;
    else other = "";
    int space = screen.height > fixed ? screen.height - fixed : 0;
    int active_rows = running < space ? running : space;
    if (queued && space > 1 && active_rows == space) active_rows--;
    int queue_rows = space - active_rows;
    int extra = queue_rows > queued ? queue_rows - queued : 0;

    if (roomy) sw_line(&screen, "", NULL);
    if (running) sw_line(&screen, sw_fmt("Running  %d/%d%s", s->busy, s->limit, running > active_rows ?
                        sw_fmt("   +%d more", running - active_rows) : ""), heading);
    for (SwJob *job = s->jobs; job && active_rows; job = job->next, active_rows--) {
        char elapsed[32];
        format_duration_short((int64_t)difftime(now, job->claimed_at), elapsed, sizeof(elapsed));
        bool blocked;
        TicketStatus status = sw_job_status(job, list, count, &blocked);
        const char *state = blocked ? "   Handed off" : status == STATUS_OPEN ? "   Waiting" :
                            status == STATUS_IN_PROGRESS ? "" : "   Finishing";
        sw_task_row(&screen, title_width, job->title,
                    sw_fmt("%s   %s%s", elapsed, job->label, state), NULL);
    }

    if (roomy && running && queued) sw_line(&screen, "", NULL);
    if (stalled) sw_line(&screen, q->cause, screen.color ? "\033[33m" : NULL);
    if (queued) sw_line(&screen, sw_fmt("Queue  %d%s   %d ready%s%s", queued, queued > queue_rows ?
                       sw_fmt("   +%d more", queued - queue_rows) : "", q->ready[s->queue],
                       q->blocked ? sw_fmt("   %d blocked", q->blocked) : "",
                       q->review ? sw_fmt("   %d for review", q->review) : ""), heading);
    for (size_t i = 0; i < q->selected && queue_rows; i++) {
        const Ticket *t = q->items[i];
        if (ticket_effective_status(t) != STATUS_OPEN) continue;
        queue_rows--;
        bool review = sw_find_job(s->skipped, t->id) != NULL;
        if (!review && !dependencies_done(t)) {
            sw_blocked_row(&screen, s, t, list, count, title_width, &extra);
            continue;
        }
        const char *state = review ? sw_fmt("Review  %s  %s", t->id,
                                   !strcmp(t->handoff_reason, "blocked") ? "blocked handoff" : "worker failure")
                          : t->workspace_branch[0] || t->lease_expired ? "Handoff" : "Ready";
        const char *color = !strcmp(state, "Ready") ? "\033[32m" : "\033[33m";
        sw_task_row(&screen, title_width, t->title, state, screen.color ? color : NULL);
    }
    if (!queued && !running && q->held) {
        sw_line(&screen, sw_fmt("Claimed by other workers  %d", q->held), heading);
        for (size_t i = 0; i < q->selected && space > 1; i++) {
            const Ticket *t = q->items[i];
            sw_line(&screen, sw_fmt("  %s  %s  %s", t->id, t->claimed_by, t->title), NULL);
            space--;
        }
    } else if (!queued && !running) sw_line(&screen, "Waiting for tickets", NULL);
    if (roomy) sw_line(&screen, "", NULL);
    if (*other) sw_line(&screen, other, NULL);
    if (details) sw_line(&screen, sw_details_command(s), NULL);
    if (s->notice[0]) sw_line(&screen, s->notice, screen.color ? "\033[33m" : NULL);
    sw_line(&screen, sw_controls(s, screen.width), NULL);
    sb_append(&screen.output, "\033[J");
    fwrite(screen.output.data, 1, screen.output.len, stderr);
    sb_free(&screen.output);
}

/* Check the network at startup, before a batch of claims and on completion.
 * While waiting, only check the local tracking ref. A publish from a still
 * open pane can advance it after that pane has already freed its slot. */
static bool sw_refresh(Swarm *s, bool announce) {
    SyncResult r = sync_resolve(s->root, s->branch, true);
    if (!r.base && r.offline_base) {
        /* Preserve offline operation for a branch that has never been fetched. */
        r.base = r.offline_base;
        r.status = sw_fmt("%s, no tracking ref, using local %.10s", r.status, r.base);
    }
    const char *status = r.base ? r.status : sw_fmt("dispatch paused: %s", r.status);
    if (announce && !s->dashboard && strcmp(s->sync, status)) sw_event(s, "%s", status);
    copy_str(s->sync, sizeof(s->sync), status);
    copy_str(s->base, sizeof(s->base), r.base ? r.base : "");
    copy_str(s->tracking, sizeof(s->tracking), r.tip ? r.tip : "");
    s->retry = !r.base || r.held ? sw_now() + 30 : 0;
    return r.base != NULL;
}

/* Read Ctrl-K immediately in the foreground supervisor only. Keep ISIG so
 * Ctrl-C can still interrupt a busy supervisor. Never read a pipe. */
static bool sw_keyboard(struct termios *saved) {
    if (tcgetpgrp(STDIN_FILENO) != getpgrp() || tcgetattr(STDIN_FILENO, saved)) return false;
    struct termios mode = *saved;
    mode.c_lflag &= ~(ICANON | ECHO);
    mode.c_cc[VMIN] = mode.c_cc[VTIME] = 0;
    return tcsetattr(STDIN_FILENO, TCSANOW, &mode) == 0;
}

static bool sw_stopping(Swarm *s) {
    if (!sw_stop && !s->cancel && s->keyboard && tcgetpgrp(STDIN_FILENO) == getpgrp()) {
        char keys[256];
        ssize_t n = read(STDIN_FILENO, keys, sizeof(keys));
        if (n > 0 && !sw_stop && memchr(keys, '\013', (size_t)n)) s->cancel = true;
    }
    return sw_stop || s->cancel;
}

typedef enum { SW_START, SW_POLL, SW_FETCH } SwScan;

static bool sw_scan(Swarm *s, SwScan mode) {
    /* Startup has already refreshed this checkout before opening the UI. */
    if (mode == SW_POLL && s->retry && sw_now() >= s->retry) mode = SW_FETCH;
    if (mode == SW_POLL && s->tracking[0] && !s->retry) {
        const char *tracked = sw_capture(s->root, SW_ARGS("git", "rev-parse", "--verify", "@{upstream}"), true);
        if (tracked && strcmp(tracked, s->tracking)) mode = SW_FETCH;
    }
    if (mode == SW_FETCH && !sw_refresh(s, true) && s->once) return false;

    Ticket *list = NULL;
    size_t count = 0;
    time_t now = time(NULL);
    if (!sw_snapshot(s, &list, &count, now)) return false;
    bool ok = true;
    sw_capacity(s, sw_working(s, list, count));
    for (size_t i = 0; i < count && s->busy < s->limit && !sw_stop; i++) {
        Ticket *t = &list[i];
        if (!sw_queued(s, t) || sw_find_job(s->skipped, t->id)) continue;
        resolve_dependencies(s->store, t, now, list, count);
        if (!ticket_is_available(t)) continue;
        if (!s->base[0] || sw_stopping(s)) break;
        if (mode == SW_POLL) {
            /* The fetch may change the queue. Read it again before claiming. */
            for (size_t j = 0; j < count; j++) ticket_free(&list[j]);
            free(list);
            return sw_scan(s, SW_FETCH);
        }
        SwJob *job = calloc(1, sizeof(*job));
        if (!job) {
            perror("swarm job");
            ok = false;
            break;
        }
        copy_str(job->id, sizeof(job->id), t->id);
        SwWorker *w = sw_next(s);
        char *opts[] = {t->id,
                        "--by",
                        sw_fmt("swarm/%s", sw_basename(w->binary)),
                        "--ttl",
                        "30m"};
        Ticket claimed;
        int rc = cmd_claim(s->store, 5, opts, &claimed, s->queue);
        if (rc) {
            free(job);
            /* A competing dispatcher may have claimed this ticket. */
            Ticket current;
            bool loaded = load_ticket_file(s->store, t->id, false, &current);
            if (loaded) {
                char host[MAX_SMALL_LEN];
                get_local_host_id(host, sizeof(host));
                ticket_eval_lease(&current, time(NULL), host);
                resolve_dependencies(s->store, &current, time(NULL), NULL, 0);
            }
            bool available = loaded && ticket_queue(&current) == s->queue && ticket_is_available(&current);
            if (available) {
                ticket_free(&current);
                ok = false;
                break;
            }
            if (loaded) {
                ticket_free(t);
                *t = current;
            } else ticket_free(&current);
            continue;
        }
        copy_str(job->token, sizeof(job->token), claimed.claim_token);
        copy_str(job->assignment_id, sizeof(job->assignment_id), claimed.assignment_id);
        bool started = !sw_stop && sw_launch(s, &claimed, w, job);
        if (started) {
            /* Keep this scan's dashboard consistent with the successful claim. */
            ticket_free(t);
            *t = claimed;
        } else {
            if (!sw_stop) {
                s->failures++;
                sw_event(s, "%s could not start; check the worker log", t->id);
            }
            if (sw_return(s, job, NULL) == SW_UNCONFIRMED)
                fprintf(stderr, "swarm: could not return %s after launch failure\n", job->id);
            ticket_free(&claimed);
        }
        if (started) {
            s->rotation++;
            job->next = s->jobs;
            s->jobs = job;
            s->active++;
            sw_capacity(s, s->busy + 1);
            continue;
        }
        s->failed = true;
        job->next = s->skipped;
        s->skipped = job;
    }
    if (ok && !sw_stop && !s->cancel) {
        SwQueue q = sw_summary(s, list, count, now);
        if (mode == SW_START && !s->active && !s->failed && !q.ready[s->queue]) {
            /* A competing supervisor can win the last claim during setup. */
            sw_refuse_start(s, &q, list, count);
            ok = false;
        } else if (s->dashboard) sw_dashboard(s, &q, list, count, time(NULL));
        else sw_plain_wait(s, &q, list, count);
    }
    for (size_t i = 0; i < count; i++)
        ticket_free(&list[i]);
    free(list);
    return ok;
}

static void sw_cancel_jobs(Swarm *s) {
    fprintf(stderr, "swarm: dispatch stopped | cancelling %d worker(s)\n", s->active);
    /* Each PID is our own unreaped child. Signal the entire batch before
     * waiting so even stubborn workers share a single shutdown interval. */
    for (SwJob *job = s->jobs; job; job = job->next)
        if (kill(job->pid, SIGUSR1) && errno != ESRCH) perror("swarm cancel");
    double deadline = sw_now() + 8;
    while (s->jobs && sw_now() < deadline) {
        if (!sw_reap(s)) sw_pause(50);
    }
    for (SwJob *job = s->jobs; job; job = job->next)
        fprintf(stderr, "swarm: %s still stopping, check the worker log before resuming\n", job->id);
}

static int sw_dispatch(Swarm *s) {
    if (s->supervise && !strcmp(s->supervise, "herdr-desktop")) {
        const char *id = getenv("HC_TERMINAL_ID");
        const char *terminal = id && *id ? sw_output(NULL, SW_ARGS("hc", "get", id, "--json")) : NULL;
        const char *value = sw_member(sw_member(terminal, "labels"), "herdr.space");
        JsonParser jp = {value};
        s->desktop_space = value ? sw_string(&jp) : NULL;
        if (!s->desktop_space || !*s->desktop_space) {
            fprintf(stderr, "swarm: could not identify the Supervisor's Herdr Desktop space\n");
            return 1;
        }
    }
    struct sigaction action = {0};
    action.sa_handler = sw_interrupt;
    sigfillset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    signal(SIGQUIT, SIG_IGN);  /* No supervisor action or default core dump. */
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    signal(SIGCHLD, SIG_DFL);
    if (s->claude_env[0] && !sw_prepare_claude(s)) return 1;
    struct termios saved;
    s->keyboard = sw_keyboard(&saved);
    const char *term = getenv("TERM");
    s->dashboard = s->supervise && isatty(STDERR_FILENO) && term && strcmp(term, "dumb");
    if (!s->dashboard) {
        fprintf(stderr, "swarm: dispatching from %s on %s | limit %d%s | %s\n",
                s->root, *s->branch ? s->branch : "detached HEAD", s->limit,
                s->queue == QUEUE_ISOLATED ? " | isolated tests only" :
                s->queue == QUEUE_TEST ? " | tests only" : "", sw_controls(s, INT_MAX));
        sw_event(s, "%s", s->sync);
    }
    int ticks = 0;
    bool first = true;
    while (!sw_stopping(s)) {
        bool ended = sw_reap(s);
        /* Scan even with every slot taken: a finished ticket frees its slot
         * before the worker's session closes. */
        if (!ticks || ended) {
            SwAlloc *mark = sw_allocations;
            bool ok = sw_scan(s, first ? SW_START : ended ? SW_FETCH : SW_POLL);
            first = false;
            sw_clear(mark);
            if (!ok) {
                s->failed = true;
                break;
            }
            if (s->once && !s->active) break;
            ticks = 10;
        }
        if (ticks) ticks--;
        if (!sw_stop && !s->cancel) sw_pause(200);
    }
    if (s->keyboard)
        while (tcsetattr(STDIN_FILENO, TCSANOW, &saved) && errno == EINTR) {}
    if (s->dashboard) {
        fputc('\n', stderr);
        if (s->run_dir[0]) fprintf(stderr, "swarm: worker logs in %s\n", s->run_dir);
    }
    if (s->cancel)
        sw_cancel_jobs(s);
    else if (sw_stop || s->active)
        fprintf(stderr, "swarm: dispatch stopped | %d assigned ticket(s) continue to completion\n",
                s->active);
    else
        fprintf(stderr, "swarm: no more eligible tickets for this run\n");
    while (s->jobs) {
        SwJob *j = s->jobs;
        s->jobs = j->next;
        free(j);
    }
    while (s->skipped) {
        SwJob *j = s->skipped;
        s->skipped = j->next;
        free(j);
    }
    sb_free(&s->waiting);
    if (s->cancel) return 130;
    return sw_stop ? 128 + sw_stop : (int)s->failed;
}

static char *sw_resolve_store(const char *path) {
    char *resolved = realpath(path, NULL);
    if (resolved) return sw_keep(resolved);
    if (errno != ENOENT) return NULL;
    char *copy = sw_keep(strdup(path));
    char *parent = realpath(dirname(copy), NULL);
    if (!parent) return NULL;
    sw_keep(parent);
    return sw_fmt("%s/%s", parent, sw_basename(path));
}

static int cmd_swarm(const char *program, const char *dir, int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[0], "--pane-worker")) return sw_pane_worker(argv[1], NULL);
    if (argc == 3 && !strcmp(argv[0], "--desktop-worker")) return sw_pane_worker(argv[1], argv[2]);
    for (int i = 0; i < argc; i++)
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            puts("Usage: agenticket swarm N [--codex [MODEL[:LEVEL]]] [--omp [MODEL[:LEVEL]]]\n"
                 "                         [--pi [MODEL[:LEVEL]]] [--claude [MODEL[:LEVEL]]]\n"
                 "                         [--antigravity [MODEL[:LEVEL]]] (alias: --agy)\n"
                 "                         [--worker PATH[:MODEL]] [--dir PATH]\n"
                 "                         [--herdr | --herdr-desktop | --tmux | --plain] [--once]\n"
                 "                         [--test [--isolated]] [--no-full-access]\n"
                 "       agenticket swarm --explain [--test [--isolated]]\n\n"
                 "Explain the local queue, owners and unfinished prerequisites without dispatch or fetch.\n"
                 "Default swarms skip tests. --test takes ordinary --type test tickets.\n"
                 "--test --isolated takes only tests tagged isolated. Run it on a dedicated machine.\n"
                 "Keep up to N workers active in this swarm. Repeat harness flags to mix models.\n"
                 "Fetch upstream before dispatch, fast-forward when safe and pin AGENTICKET_BASE.\n"
                 "A waiting worker holds its slot until it exits or its ticket closes.\n"
                 "A launch needs one ready ticket. A running swarm waits and explains blockers.\n"
                 "Each cycle shuffles the selected workers.\n"
                 "In the supervisor, Ctrl-C stops dispatch and lets workers finish.\n"
                 "Ctrl-K cancels this swarm's workers and returns their unfinished tickets.\n"
                 "Keys in a worker tab go to that agent. --once drains ready work.\n"
                 "Interactive sessions open in Herdr by default; redirected sessions use plain output.\n"
                 "Built-in workers run unattended with full access by default. Use trusted\n"
                 "checkouts only. Claude can start project MCP servers and installed language\n"
                 "servers. --no-full-access keeps each harness's configured approval policy.\n"
                 "Custom launchers manage their own permissions.");
            return 0;
        }
    Swarm s = {0};
    s.busy = -1;
    if (!sw_parse(&s, argc, argv, &dir)) {
        fprintf(stderr,
                "swarm: expected a positive worker count or --explain and valid options (see agenticket swarm --help)\n");
        return 2;
    }
    s.cli = sw_executable(program);
    s.root = SW_GIT(NULL, "rev-parse", "--show-toplevel");
    if (!s.root || !s.cli) return 1;
    s.branch = SW_GIT(s.root, "branch", "--show-current");
    const char *common = SW_GIT(s.root, "rev-parse", "--path-format=absolute", "--git-common-dir");
    if (!common || !s.branch) return 1;
    const char *parent = !strcmp(sw_basename(common), ".git") ? dirname(sw_keep(strdup(common))) : common;
    s.store = sw_fmt("%s/.tickets", parent);
    if (!dir) dir = getenv("AGENTICKET_DIR");
    if (dir && *dir && !sw_matches(sw_resolve_store(dir), sw_resolve_store(s.store))) {
        fprintf(stderr, "swarm: use the shared Git checkout's .tickets store\n");
        return 1;
    }
    setlocale(LC_CTYPE, "");
    if (s.explain) return sw_inspect_queue(&s);
    SwAlloc *mark = sw_allocations;
    bool synced = sw_refresh(&s, false);
    int refused = sw_inspect_queue(&s);
    sw_clear(mark);
    if (refused) return refused;
    if (!synced && s.once) {
        fprintf(stderr, "swarm: %s\n", s.sync);
        return 1;
    }
    for (size_t i = 0; i < s.nworkers; i++) {
        SwWorker *w = &s.workers[i];
        w->binary = sw_executable(w->name);
        if (!w->binary) {
            fprintf(stderr, "swarm: missing worker executable: %s\n", w->name);
            return 2;
        }
    }
    /* A mux re-enters this command with --supervise after the caller has
     * checked its entire selection, before any window or claim exists. */
    if (!s.supervise && !sw_check_models(&s)) return 2;
    if (setenv("AGENTICKET_DIR", s.store, 1)) {
        perror("swarm store");
        return 1;
    }
    s.rotation = s.nworkers;
    char seed[9];
    random_hex(seed, 8);
    srand((unsigned)strtoul(seed, NULL, 16));
    if (!s.backend) s.backend = isatty(0) && isatty(1) ? "herdr" : "plain";
    if (s.supervise || strcmp(s.backend, "plain")) {
        for (size_t i = 0; i < s.nworkers; i++) {
            if (strcmp(s.workers[i].name, "claude")) continue;
            if (!sw_claude_profile(&s, &s.workers[i])) return 1;
            break;
        }
    }
    return s.supervise || !strcmp(s.backend, "plain") ? sw_dispatch(&s) : sw_terminal(&s, argc, argv);
}

/* ============================================================================
 * Fast-forward pushes to every push URL of a remote
 * ============================================================================ */

/* git push sends to a remote's push URLs one after the other. Two concurrent
 * pushes can each win a different URL and leave the servers diverged for good.
 * Pushes from one repository therefore share a lock in its common Git
 * directory, held while every URL's tip is read, checked and pushed. A push is
 * fast-forward only and never forced. */
#define PUSH_FETCH_SEC 60
#define PUSH_SEND_SEC  120
#define PUSH_WAIT_SEC  600
#define PUSH_MARKER    "# agenticket push guard"

typedef struct {
    const char *url, *shown;
    const char *before, *after; /* NULL: unknown; "": the branch is missing */
    const char *result;
    bool reachable;
} PushUrl;

typedef struct {
    bool quiet, named, diverged;
    const char *cwd, *remote, *branch, *target, *tip;
    PushUrl *urls;
    size_t count;
    int lock;
    long lock_wait_ms;
    char error[MAX_PATH_BUF];
} Pusher;

static bool push_fail(Pusher *u, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(u->error, sizeof(u->error), fmt, ap);
    va_end(ap);
    return false;
}

/* Git prints push URLs without their user information. */
static const char *pub_anonymize(const char *url) {
    const char *at = strchr(url, '@'), *colon = strchr(url, ':'), *slash = strchr(url, '/');
    if (!at || !colon || (slash && slash < colon)) return url;
    const char *scheme = strstr(url, "://");
    if (!scheme) return strchr(at + 1, ':') ? at + 1 : url;
    const char *path = strchr(scheme + 3, '/');
    if (path && path < at) return url;
    return sw_fmt("%.*s%s", (int)(scheme + 3 - url), url, at + 1);
}

static const char *push_short(const char *sha) {
    return sha && *sha ? sw_fmt("%.7s", sha) : "none";
}

/* A configured remote stands for its push URLs in config order and has a
 * tracking ref; anything else is a single URL. */
static bool push_setup(Pusher *u, const char *cwd, const char *remote, const char *branch, bool quiet) {
    u->cwd = cwd;
    u->remote = remote;
    u->branch = branch;
    u->quiet = quiet;
    u->lock = -1;
    const char *remotes = sw_capture(cwd, SW_ARGS("git", "remote"), true);
    for (const char *r = remotes ? remotes : ""; *r && !u->named;) {
        size_t len = strcspn(r, "\n");
        u->named = len == strlen(remote) && !strncmp(r, remote, len);
        r += len + (r[len] == '\n');
    }
    u->target = sw_fmt("%s/%s", u->named ? remote : pub_anonymize(remote), branch);
    const char *urls = u->named ? sw_capture(cwd, SW_ARGS("git", "remote", "get-url", "--push", "--all", remote), true)
                                : remote;
    if (!urls || !*urls) return push_fail(u, "remote %s has no push URL", remote);
    size_t max = 1;
    for (const char *s = urls; *s; s++) max += *s == '\n';
    u->urls = sw_keep(calloc(max, sizeof(PushUrl)));
    for (const char *s = urls; *s;) {
        size_t len = strcspn(s, "\n");
        if (len) {
            PushUrl *x = &u->urls[u->count++];
            x->url = sw_fmt("%.*s", (int)len, s);
            x->shown = pub_anonymize(x->url);
            x->result = "not_pushed";
            if (*x->url == '-') return push_fail(u, "refusing a push URL that starts with '-': %s", x->shown);
        }
        s += len + (s[len] == '\n');
    }
    return u->count ? true : push_fail(u, "remote %s has no push URL", remote);
}

/* One lock per repository: linked worktrees share the common Git directory.
 * The file is opened once; closing any descriptor of it would drop the lock. */
static bool push_lock(Pusher *u, double wait) {
    const char *common = sw_capture(u->cwd, SW_ARGS("git", "rev-parse", "--path-format=absolute",
                                                    "--git-common-dir"), true);
    if (!common || !*common) return push_fail(u, "not inside a Git repository");
    const char *path = sw_fmt("%s/agenticket-push.lock", common);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return push_fail(u, "could not open the push lock %s: %s", path, strerror(errno));
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    double start = sw_now(), deadline = start + wait;
    while (fcntl(fd, F_SETLK, &fl) == -1) {
        if (sw_stop) {
            close(fd);
            return push_fail(u, "interrupted while waiting for the push lock");
        }
        if (errno != EACCES && errno != EAGAIN && errno != EINTR) {
            int err = errno;
            close(fd);
            return push_fail(u, "could not lock %s: %s", path, strerror(err));
        }
        if (sw_now() >= deadline) {
            struct flock holder = fl;
            long pid = !fcntl(fd, F_GETLK, &holder) && holder.l_type != F_UNLCK ? (long)holder.l_pid : 0;
            close(fd);
            u->lock_wait_ms = (long)((sw_now() - start) * 1000);
            return push_fail(u, "timed out after %g s waiting for the push lock %s%s", wait, path,
                             pid ? sw_fmt(", held by pid %ld", pid) : "");
        }
        sw_pause(50);
    }
    u->lock = fd;
    u->lock_wait_ms = (long)((sw_now() - start) * 1000);
    return true;
}

static void push_unlock(Pusher *u) {
    release_lock(u->lock);
    u->lock = -1;
}

static bool push_ancestor(const Pusher *u, const char *older, const char *newer) {
    return !sw_run_io(u->cwd, SW_ARGS("git", "merge-base", "--is-ancestor", older, newer), NULL, true);
}

static void push_track(const Pusher *u, const char *commit) {
    if (u->named)
        sw_run_io(u->cwd, SW_ARGS("git", "update-ref", "-m", "agenticket push",
                                  sw_fmt("refs/remotes/%s/%s", u->remote, u->branch), commit), NULL, true);
}

/* Read the branch tip of every push URL through a private ref, then find the
 * newest tip, the one that contains all the others. A missing branch counts
 * as empty. Fails when no URL answers or when the tips have diverged. */
static bool push_tips(Pusher *u) {
    char rnd[9];
    random_hex(rnd, 8);
    size_t reachable = 0;
    u->tip = NULL;
    u->diverged = false;
    for (size_t i = 0; i < u->count; i++) {
        PushUrl *x = &u->urls[i];
        const char *ref = sw_fmt("refs/agenticket/push-%ld-%s-%lu", (long)getpid(), rnd, (unsigned long)i);
        int rc = sw_run_bounded(u->cwd, SW_ARGS("git", "fetch", "--quiet", "--no-tags", "--no-write-fetch-head",
                                                x->url, sw_fmt("+refs/heads/%s:%s", u->branch, ref)),
                                PUSH_FETCH_SEC, NULL, true);
        x->before = rc ? NULL : sw_capture(u->cwd, SW_ARGS("git", "rev-parse", "--verify", "--quiet",
                                                           sw_fmt("%s^{commit}", ref)), true);
        sw_run_io(u->cwd, SW_ARGS("git", "update-ref", "-d", ref), NULL, true);
        if (x->before && !*x->before) x->before = NULL;
        if (!x->before) {
            StrBuf out = {0};
            rc = sw_run_bounded(u->cwd, SW_ARGS("git", "ls-remote", x->url, sw_fmt("refs/heads/%s", u->branch)),
                                PUSH_FETCH_SEC, &out, u->quiet);
            if (rc == 0 && !out.len) x->before = "";
            sb_free(&out);
        }
        x->reachable = x->before != NULL;
        x->after = x->before;
        x->result = x->reachable ? "not_pushed" : "unreachable";
        reachable += x->reachable;
    }
    if (!reachable) return push_fail(u, "could not reach any push URL of %s", u->target);
    bool known = false;
    for (size_t i = 0; i < u->count && !u->tip; i++) {
        const char *tip = u->urls[i].before;
        if (!tip || !*tip) continue;
        known = true;
        bool newest = true;
        for (size_t k = 0; k < u->count && newest; k++) {
            const char *other = u->urls[k].before;
            newest = !other || !*other || !strcmp(other, tip) || push_ancestor(u, other, tip);
        }
        if (newest) u->tip = tip;
    }
    if (!known || u->tip) return true;
    u->diverged = true;
    StrBuf list = {0};
    for (size_t i = 0; i < u->count; i++) {
        const PushUrl *x = &u->urls[i];
        if (i) sb_append(&list, ", ");
        sb_append(&list, x->shown);
        sb_append(&list, !x->before ? " (unreachable)" : !*x->before ? " (no branch)"
                                                                     : sw_fmt(" at %s", push_short(x->before)));
    }
    push_fail(u, "%s has diverged across its push URLs: %s; nothing was pushed. Repair the servers by hand "
                 "so that one tip contains the others, then push again", u->target, list.data);
    sb_free(&list);
    return false;
}

/* Push the commit to every reachable URL that does not hold it, one URL at a
 * time in config order, stopping at the first refusal so that no later URL
 * moves past an earlier one. The guard hook lets these pushes through.
 * Returns 0 when every reachable URL holds the commit, 1 when a URL refused it
 * because its branch moved, and 2 after any other failure. */
static int push_send(Pusher *u, const char *commit, const char *result) {
    const char *saved = getenv("AGENTICKET_PUSH");
    if (saved) saved = sw_fmt("%s", saved);
    setenv("AGENTICKET_PUSH", "1", 1);
    int rc = 0;
    bool took = false;
    for (size_t i = 0; i < u->count && !rc; i++) {
        PushUrl *x = &u->urls[i];
        if (!x->reachable) continue;
        if (!strcmp(x->after, commit)) {
            if (!strcmp(x->result, "not_pushed") && !strcmp(result, "pushed")) x->result = "up_to_date";
            continue;
        }
        StrBuf out = {0};
        int code = sw_run_bounded(u->cwd, SW_ARGS("git", "push", "--porcelain", x->url,
                                                  sw_fmt("%s:refs/heads/%s", commit, u->branch)),
                                  PUSH_SEND_SEC, &out, u->quiet);
        const char *report = out.data ? out.data : "";
        if (code == 0 && strncmp(report, "!\t", 2) && !strstr(report, "\n!\t")) {
            x->after = commit;
            x->result = result;
            took = true;
        } else {
            x->result = "rejected";
            rc = strstr(report, "(fetch first)") || strstr(report, "(non-fast-forward)") ? 1 : 2;
        }
        sb_free(&out);
    }
    if (saved) setenv("AGENTICKET_PUSH", saved, 1);
    else unsetenv("AGENTICKET_PUSH");
    if (took) push_track(u, commit);
    return rc;
}

/* URLs that do not hold the commit; all of them before any tip was read. */
static size_t push_missing(const Pusher *u, const char *commit, const char **out) {
    size_t n = 0;
    for (size_t i = 0; i < u->count; i++)
        if (!commit || !u->urls[i].after || strcmp(u->urls[i].after, commit)) out[n++] = u->urls[i].shown;
    return n;
}

static void push_list_failures(const Pusher *u, const char *commit, StrBuf *sb) {
    bool first = true;
    for (size_t i = 0; i < u->count; i++) {
        const PushUrl *x = &u->urls[i];
        if (x->after && !strcmp(x->after, commit)) continue;
        if (!first) sb_append(sb, ", ");
        first = false;
        sb_append(sb, x->shown);
        sb_append(sb, sw_fmt(" (%s)", x->result));
    }
}

/* ============================================================================
 * Publishing ticket records onto an upstream branch
 * ============================================================================ */

/* The commit is built from the fetched tip with a private index file in the
 * Git directory. The store checkout's HEAD, index, working tree and branches
 * are never touched. Unrelated TICKETS.md rows are kept byte for byte. */
#define PUBLISH_ATTEMPTS  3
#define PUBLISH_FETCH_SEC 60

typedef struct {
    const char *id, *path, *blob, *status, *title, *row;
    size_t row_len;
    bool active;
    TicketPriority priority;
    time_t created_at;
} PubTicket;

typedef struct {
    const char *text;
    size_t len;
    char id[MAX_SMALL_LEN];
    TicketPriority priority;
    time_t created_at;
    bool created_known;
} PubRow;

typedef struct {
    PubRow *rows;
    size_t count;
} PubSection;

typedef struct {
    bool quiet, pushed, already;
    const char *store, *root, *prefix, *overview, *ticket_dir, *index;
    const char *remote, *branch, *target, *tip, *commit;
    PubTicket *tickets;
    size_t count;
    const char **failed;
    size_t nfailed;
    int attempts;
    char error[MAX_PATH_BUF];
} Publish;

#define PUB_GIT(p, ...)   sw_capture((p)->root, SW_ARGS("git", __VA_ARGS__), (p)->quiet)
#define PUB_PROBE(p, ...) sw_capture((p)->root, SW_ARGS("git", __VA_ARGS__), true)

static bool pub_fail(Publish *p, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->error, sizeof(p->error), fmt, ap);
    va_end(ap);
    return false;
}

/* Find the repository that owns the store and the store's path inside it. */
static bool pub_locate(Publish *p) {
    const char *root = sw_capture(p->store, SW_ARGS("git", "rev-parse", "--show-toplevel"), true);
    if (root && *root) {
        p->root = root;
        p->prefix = sw_capture(p->store, SW_ARGS("git", "rev-parse", "--show-prefix"), true);
    } else {
        const char *bare = sw_capture(p->store, SW_ARGS("git", "rev-parse", "--is-bare-repository"), true);
        char *parent = bare && !strcmp(bare, "true") ? realpath(sw_fmt("%s/..", p->store), NULL) : NULL;
        if (!parent) return pub_fail(p, "the ticket store is not inside a Git repository");
        p->root = sw_keep(parent);
        p->prefix = sw_fmt("%s/", sw_basename(p->store));
    }
    if (!p->prefix) return pub_fail(p, "could not locate the ticket store in its repository");
    size_t len = strlen(p->prefix), tail = sizeof(".tickets/") - 1;
    if (overview_is_standard(p->store)) {
        if (len < tail || strcmp(p->prefix + len - tail, ".tickets/"))
            return pub_fail(p, "could not locate the ticket store in its repository");
        p->ticket_dir = ".tickets/";
        p->overview = sw_fmt("%.*sTICKETS.md", (int)(len - tail), p->prefix);
    } else {
        p->ticket_dir = "./";
        p->overview = sw_fmt("%sTICKETS.md", p->prefix);
    }
    char rnd[9];
    random_hex(rnd, 8);
    p->index = PUB_PROBE(p, "rev-parse", "--path-format=absolute", "--git-path",
                         sw_fmt("agenticket-publish-%ld-%s.index", (long)getpid(), rnd));
    return p->index && *p->index ? true : pub_fail(p, "could not locate the Git directory");
}

/* --onto names a configured remote and a branch; otherwise use the upstream
 * of the store checkout's current branch. */
static bool pub_target(Publish *p, const char *onto) {
    if (onto) {
        const char *remotes = PUB_PROBE(p, "remote");
        size_t best = 0;
        for (const char *r = remotes ? remotes : ""; *r;) {
            size_t len = strcspn(r, "\n");
            if (len > best && !strncmp(onto, r, len) && onto[len] == '/' && onto[len + 1]) best = len;
            r += len + (r[len] == '\n');
        }
        if (!best) return pub_fail(p, "--onto must name a configured remote and its branch, as in origin/main");
        p->remote = sw_fmt("%.*s", (int)best, onto);
        p->branch = onto + best + 1;
    } else {
        const char *head = PUB_PROBE(p, "symbolic-ref", "--quiet", "--short", "HEAD");
        const char *remote = head && *head ? PUB_PROBE(p, "config", "--get", sw_fmt("branch.%s.remote", head)) : NULL;
        const char *merge = remote ? PUB_PROBE(p, "config", "--get", sw_fmt("branch.%s.merge", head)) : NULL;
        const size_t heads = sizeof("refs/heads/") - 1;
        if (!merge || !*remote || !strcmp(remote, ".") || strncmp(merge, "refs/heads/", heads) || !merge[heads])
            return pub_fail(p, "the store checkout's branch has no upstream; pass --onto <remote>/<branch>");
        p->remote = remote;
        p->branch = merge + heads;
    }
    p->target = sw_fmt("%s/%s", p->remote, p->branch);
    if (!PUB_PROBE(p, "check-ref-format", sw_fmt("refs/heads/%s", p->branch)))
        return pub_fail(p, "invalid target branch: %s", p->branch);
    return true;
}

static const char *pub_hash(const Publish *p, const char *path, const StrBuf *data) {
    StrBuf out = {0};
    if (sw_run_input(p->root, SW_ARGS("git", "hash-object", "-w", "--stdin", sw_fmt("--path=%s", path)),
                     data, &out, p->quiet) || !out.len) {
        sb_free(&out);
        return NULL;
    }
    if (out.data[out.len - 1] == '\n') out.data[--out.len] = '\0';
    return sw_keep(out.data);
}

/* Read each ticket once, so its blob and its TICKETS.md row agree. */
static bool pub_snapshot(Publish *p, PubTicket *pt, time_t now, const char *host) {
    char path[MAX_PATH_BUF];
    struct stat st;
    StrBuf content = {0};
    Ticket t;
    ticket_init(&t);
    bool ok = ticket_file_path(p->store, pt->id, path, sizeof(path)) && lstat(path, &st) == 0 &&
              S_ISREG(st.st_mode) && read_entire_file(path, &content) && content.data &&
              parse_ticket_content(content.data, pt->id, false, &t);
    if (ok) {
        ticket_eval_lease(&t, now, host);
        TicketStatus status = ticket_effective_status(&t);
        StrBuf row = {0};
        append_overview_row(&row, &t, p->ticket_dir);
        pt->row = sw_keep(row.data);
        pt->row_len = row.len;
        pt->active = status_is_active(status);
        pt->priority = t.priority;
        pt->created_at = t.created_at;
        pt->status = status_to_str(status);
        pt->title = sw_fmt("%s", t.title);
        pt->path = sw_fmt("%s%s.md", p->prefix, pt->id);
        pt->blob = pub_hash(p, pt->path, &content);
    }
    ticket_free(&t);
    sb_free(&content);
    if (!ok) return pub_fail(p, "ticket not found: %s", pt->id);
    return pt->blob ? true : pub_fail(p, "could not store %s in Git", pt->path);
}

/* Fetch into a private ref so concurrent fetches cannot swap the tip. */
static const char *pub_fetch(Publish *p) {
    char rnd[9];
    random_hex(rnd, 8);
    const char *ref = sw_fmt("refs/agenticket/publish-%ld-%s", (long)getpid(), rnd);
    StrBuf ignored = {0};
    int rc = sw_run_bounded(p->root, SW_ARGS("git", "fetch", "--quiet", "--no-tags", "--no-write-fetch-head",
                                             p->remote, sw_fmt("+refs/heads/%s:%s", p->branch, ref)),
                            PUBLISH_FETCH_SEC, &ignored, p->quiet);
    sb_free(&ignored);
    const char *tip = rc ? NULL : PUB_PROBE(p, "rev-parse", "--verify", "--quiet", sw_fmt("%s^{commit}", ref));
    sw_run_io(p->root, SW_ARGS("git", "update-ref", "-d", ref), NULL, true);
    if (!tip || !*tip) {
        pub_fail(p, "could not fetch %s", p->target);
        return NULL;
    }
    return tip;
}

/* The created time is immutable, so the store's copy can order a row that the
 * tip lists. The row itself and its priority come from the tip. */
static time_t pub_created_at(const Publish *p, const char *tip, const char *id) {
    Ticket t;
    time_t created = 0;
    if (load_ticket_file(p->store, id, false, &t)) {
        created = t.created_at;
    } else {
        ticket_free(&t);
        ticket_init(&t);
        const char *content = PUB_PROBE(p, "cat-file", "blob", sw_fmt("%s:%s%s.md", tip, p->prefix, id));
        if (content && parse_ticket_content(content, id, false, &t)) created = t.created_at;
    }
    ticket_free(&t);
    return created;
}

static const char *pub_parse_section(const char *s, bool active, PubSection *sec) {
    const char *heading = overview_heading(active), *empty = overview_empty(active);
    if (strncmp(s, heading, strlen(heading))) return NULL;
    s += strlen(heading);
    if (!strncmp(s, empty, strlen(empty))) return s + strlen(empty);
    if (strncmp(s, overview_table, strlen(overview_table))) return NULL;
    s += strlen(overview_table);
    while (!strncmp(s, "| [", 3)) {
        const char *end = strchr(s, '\n'), *link = strstr(s, "](");
        if (!end || !link || link > end || (size_t)(link - s - 3) >= MAX_SMALL_LEN) return NULL;
        PubRow *r = &sec->rows[sec->count];
        memset(r, 0, sizeof(*r));
        memcpy(r->id, s + 3, (size_t)(link - s - 3));
        /* Cells escape '|', so " | " only separates them. Skip the status cell. */
        const char *cell = strstr(link, ") | ");
        cell = cell && cell < end ? strstr(cell + 4, " | ") : NULL;
        const char *cell_end = cell && cell < end ? strstr(cell + 3, " | ") : NULL;
        char prio[16];
        if (!is_valid_id(r->id) || !cell_end || cell_end > end || (size_t)(cell_end - cell - 3) >= sizeof(prio))
            return NULL;
        memcpy(prio, cell + 3, (size_t)(cell_end - cell - 3));
        prio[cell_end - cell - 3] = '\0';
        if (!str_to_prio(prio, &r->priority)) return NULL;
        r->text = s;
        r->len = (size_t)(end + 1 - s);
        sec->count++;
        s = end + 1;
    }
    return sec->count ? s : NULL;
}

static void pub_emit_section(StrBuf *out, const PubSection *sec, bool active) {
    sb_append(out, overview_heading(active));
    if (!sec->count) {
        sb_append(out, overview_empty(active));
        return;
    }
    sb_append(out, overview_table);
    for (size_t i = 0; i < sec->count; i++) sb_append_mem(out, sec->rows[i].text, sec->rows[i].len);
}

static void pub_emit_overview(StrBuf *out, const char *intro, size_t intro_len, const PubSection *sec) {
    sb_append_mem(out, intro, intro_len);
    pub_emit_section(out, &sec[0], true);
    sb_append_char(out, '\n');
    pub_emit_section(out, &sec[1], false);
}

/* Replace only the published tickets' rows in the tip's TICKETS.md. Each row
 * moves to the section of its status, at the position the renderer uses. */
static bool pub_overview(Publish *p, const char *tip, const char *content, size_t len, StrBuf *out) {
    size_t lines = p->count + 1;
    for (size_t i = 0; i < len; i++) lines += content[i] == '\n';
    PubSection sec[2] = {{sw_keep(calloc(lines, sizeof(PubRow))), 0}, {sw_keep(calloc(lines, sizeof(PubRow))), 0}};
    const char *intro = content;
    size_t intro_len = 0;
    if (content) {
        const char *active = strstr(content, "\n## Active tickets\n\n");
        const char *rest = active && strlen(content) == len && !strncmp(content, overview_marker, strlen(overview_marker))
                           ? pub_parse_section(active + 1, true, &sec[0]) : NULL;
        rest = rest && *rest == '\n' ? pub_parse_section(rest + 1, false, &sec[1]) : NULL;
        intro_len = active ? (size_t)(active + 1 - content) : 0;
        StrBuf check = {0};
        if (rest && !*rest) pub_emit_overview(&check, intro, intro_len, sec);
        bool same = check.data && check.len == len && !memcmp(check.data, content, len);
        sb_free(&check);
        if (!same)
            return pub_fail(p, "%s on %s is not in the layout agenticket generates; refresh it there with "
                               "agenticket init and commit it first", p->overview, p->target);
    } else {
        intro = sw_fmt("%s%s", overview_marker, overview_intro);
        intro_len = strlen(intro);
    }
    for (size_t i = 0; i < p->count; i++) {
        for (int k = 0; k < 2; k++) {
            size_t kept = 0;
            for (size_t r = 0; r < sec[k].count; r++)
                if (strcmp(sec[k].rows[r].id, p->tickets[i].id)) sec[k].rows[kept++] = sec[k].rows[r];
            sec[k].count = kept;
        }
    }
    for (size_t i = 0; i < p->count; i++) {
        const PubTicket *t = &p->tickets[i];
        PubSection *s = &sec[t->active ? 0 : 1];
        size_t at = 0;
        for (; at < s->count; at++) {
            PubRow *r = &s->rows[at];
            if (r->priority == t->priority && !r->created_known) {
                r->created_at = pub_created_at(p, tip, r->id);
                r->created_known = true;
            }
            if (compare_ticket_order(t->priority, t->created_at, t->id, r->priority, r->created_at, r->id) < 0) break;
        }
        memmove(&s->rows[at + 1], &s->rows[at], (s->count - at) * sizeof(PubRow));
        PubRow *row = &s->rows[at];
        memset(row, 0, sizeof(*row));
        row->text = t->row;
        row->len = t->row_len;
        copy_str(row->id, sizeof(row->id), t->id);
        row->priority = t->priority;
        row->created_at = t->created_at;
        row->created_known = true;
        s->count++;
    }
    pub_emit_overview(out, intro, intro_len, sec);
    return true;
}

/* Build the tree of the tip with only the published records changed. */
static const char *pub_tree(Publish *p, const char *tip) {
    const char *listing = PUB_PROBE(p, "ls-tree", "--full-tree", tip, "--", p->overview);
    if (!listing) {
        pub_fail(p, "could not read %s", p->target);
        return NULL;
    }
    const char *mode = "100644", *content = NULL;
    size_t len = 0;
    if (*listing) {
        char m[16], type[16], hash[128];
        if (sscanf(listing, "%15s %15s %127s", m, type, hash) != 3 || strcmp(type, "blob") || !strcmp(m, "120000")) {
            pub_fail(p, "%s on %s is not a regular file", p->overview, p->target);
            return NULL;
        }
        mode = sw_fmt("%s", m);
        StrBuf blob = {0};
        if (sw_run_io(p->root, SW_ARGS("git", "cat-file", "blob", hash), &blob, true)) {
            sb_free(&blob);
            pub_fail(p, "could not read %s on %s", p->overview, p->target);
            return NULL;
        }
        len = blob.len;
        content = sw_keep(blob.data ? blob.data : strdup(""));
    }
    StrBuf text = {0};
    const char *overview_blob = pub_overview(p, tip, content, len, &text) ? pub_hash(p, p->overview, &text) : NULL;
    sb_free(&text);
    if (!overview_blob) {
        if (!p->error[0]) pub_fail(p, "could not store %s in Git", p->overview);
        return NULL;
    }
    unlink(p->index);
    if (setenv("GIT_INDEX_FILE", p->index, 1)) {
        pub_fail(p, "could not set up a private index");
        return NULL;
    }
    bool ok = !sw_run_io(p->root, SW_ARGS("git", "read-tree", tip), NULL, p->quiet);
    for (size_t i = 0; ok && i < p->count; i++)
        ok = !sw_run_io(p->root, SW_ARGS("git", "update-index", "--add", "--cacheinfo",
                                         sw_fmt("100644,%s,%s", p->tickets[i].blob, p->tickets[i].path)),
                        NULL, p->quiet);
    ok = ok && !sw_run_io(p->root, SW_ARGS("git", "update-index", "--add", "--cacheinfo",
                                           sw_fmt("%s,%s,%s", mode, overview_blob, p->overview)),
                          NULL, p->quiet);
    const char *tree = ok ? PUB_GIT(p, "write-tree") : NULL;
    unsetenv("GIT_INDEX_FILE");
    unlink(p->index);
    if (!tree || !*tree) {
        pub_fail(p, "could not build the commit on %s", p->target);
        return NULL;
    }
    return tree;
}

static bool pub_commit(Publish *p, const char *tree, const char *subject) {
    StrBuf body = {0};
    for (size_t i = 0; i < p->count; i++) {
        const PubTicket *t = &p->tickets[i];
        if (i) sb_append_char(&body, '\n');
        sb_append(&body, t->id);
        sb_append(&body, " (");
        sb_append(&body, t->status);
        sb_append(&body, "): ");
        sb_append(&body, t->title);
    }
    p->commit = PUB_GIT(p, "commit-tree", tree, "-p", p->tip, "-m", subject, "-m", body.data);
    sb_free(&body);
    return p->commit && *p->commit ? true : pub_fail(p, "could not create the commit on %s", p->target);
}

/* Report the push URLs that do not hold the commit. */
static void pub_failures(Publish *p, const Pusher *u) {
    p->failed = sw_keep(calloc(u->count, sizeof(*p->failed)));
    p->nfailed = push_missing(u, p->commit, p->failed);
}

/* With --push the whole fetch, build and push loop holds the push lock, its
 * base is the newest tip across all push URLs, and the commit goes through
 * the per-URL push of agenticket push. */
static bool pub_attempts(Publish *p, Pusher *u, const char *subject) {
    int rc = 0;
    for (p->attempts = 1;; p->attempts++) {
        p->commit = NULL;
        if (u) {
            if (!push_tips(u)) return pub_fail(p, "%s", u->error);
            p->tip = u->tip;
            if (!p->tip) return pub_fail(p, "could not fetch %s", p->target);
        } else {
            p->tip = pub_fetch(p);
        }
        const char *tree = p->tip ? pub_tree(p, p->tip) : NULL;
        if (!tree) return false;
        const char *tip_tree = PUB_PROBE(p, "rev-parse", "--verify", sw_fmt("%s^{tree}", p->tip));
        if (tip_tree && !strcmp(tree, tip_tree)) {
            bool lagging = false;
            for (size_t i = 0; u && i < u->count; i++)
                lagging = lagging || (u->urls[i].reachable && strcmp(u->urls[i].after, p->tip));
            if (p->attempts == 1 && !lagging) {
                p->already = true;
                return true;
            }
            /* An earlier attempt reached some push URLs; bring the others along. */
            p->commit = p->tip;
        } else if (!pub_commit(p, tree, subject)) {
            return false;
        }
        if (!u) return true;
        rc = push_send(u, p->commit, "pushed");
        pub_failures(p, u);
        if (!p->nfailed) {
            p->pushed = true;
            return true;
        }
        if (rc != 1 || p->attempts == PUBLISH_ATTEMPTS) break;
    }
    StrBuf urls = {0};
    for (size_t i = 0; i < p->nfailed; i++) {
        if (i) sb_append(&urls, ", ");
        sb_append(&urls, p->failed[i]);
    }
    pub_fail(p, "push to %s was not accepted for: %s%s", p->target, urls.data,
             rc == 1 ? "; the branch kept moving, gave up after 3 attempts" : "");
    sb_free(&urls);
    return false;
}

static bool pub_run(Publish *p, bool push, const char *subject) {
    if (!push) return pub_attempts(p, NULL, subject);
    Pusher u;
    memset(&u, 0, sizeof(u));
    if (!push_setup(&u, p->root, p->remote, p->branch, p->quiet) || !push_lock(&u, PUSH_WAIT_SEC))
        return pub_fail(p, "%s", u.error);
    bool ok = pub_attempts(p, &u, subject);
    push_unlock(&u);
    return ok;
}

static void pub_json_list(StrBuf *sb, const char *name, const char *const *items, size_t count) {
    sb_append(sb, ",\"");
    sb_append(sb, name);
    sb_append(sb, "\":[");
    for (size_t i = 0; i < count; i++) {
        if (i) sb_append_char(sb, ',');
        sb_append_json_str(sb, items[i]);
    }
    sb_append_char(sb, ']');
}

static void pub_json_field(StrBuf *sb, const char *name, const char *value) {
    sb_append(sb, ",\"");
    sb_append(sb, name);
    sb_append(sb, "\":");
    if (value) sb_append_json_str(sb, value);
    else sb_append(sb, "null");
}

/* Quote a shell word only when it needs it. */
static const char *pub_word(const char *s) {
    static const char plain[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789/._:@%+=,-";
    if (*s && strspn(s, plain) == strlen(s)) return s;
    StrBuf b = {0};
    sw_quote(&b, s);
    return (char *)sw_keep(b.data) + 1;
}

static void pub_report(const Publish *p, bool ok, bool push, bool as_json, const char *ids) {
    const char *command = !push && p->commit
        ? sw_fmt("agenticket push -C %s %s %s:refs/heads/%s", pub_word(p->root), pub_word(p->remote), p->commit,
                 pub_word(p->branch))
        : NULL;
    if (!as_json) {
        if (!ok) {
            fprintf(stderr, "agenticket: %s\n", p->error);
            if (p->commit) fprintf(stderr, "agenticket: the commit is %s\n", p->commit);
        } else if (p->already) {
            printf("Already published on %s: %s\n", p->target, ids);
        } else if (p->pushed) {
            printf("Published %s to %s in %s\n", ids, p->target, p->commit);
        } else {
            printf("Committed %s on %s for %s (not pushed)\nPush it with: %s\n", p->commit, p->target, ids, command);
        }
        return;
    }
    StrBuf sb = {0};
    sb_append(&sb, ok ? "{\"ok\":true" : "{\"ok\":false");
    if (!ok) pub_json_field(&sb, "error", p->error);
    const char **ids_json = sw_keep(calloc(p->count, sizeof(*ids_json)));
    for (size_t i = 0; i < p->count; i++) ids_json[i] = p->tickets[i].id;
    pub_json_list(&sb, "ids", ids_json, p->count);
    pub_json_field(&sb, "target", p->target);
    pub_json_field(&sb, "tip", p->tip);
    pub_json_field(&sb, "commit", p->commit);
    sb_append(&sb, p->pushed ? ",\"pushed\":true" : ",\"pushed\":false");
    sb_append(&sb, p->already ? ",\"already_published\":true" : ",\"already_published\":false");
    char attempts[32];
    snprintf(attempts, sizeof(attempts), ",\"attempts\":%d", p->attempts);
    sb_append(&sb, attempts);
    pub_json_list(&sb, "failed_urls", p->failed, p->nfailed);
    if (command) pub_json_field(&sb, "push_command", command);
    sb_append(&sb, "}\n");
    fputs(sb.data, ok ? stdout : stderr);
    sb_free(&sb);
}

static bool pub_author(const char *author) {
    const char *open = strchr(author, '<'), *close = open ? strchr(open, '>') : NULL;
    if (!close || close[1] || close == open + 1 || strchr(open + 1, '<')) return false;
    const char *end = open;
    while (end > author && end[-1] == ' ') end--;
    if (end == author) return false;
    const char *name = sw_fmt("%.*s", (int)(end - author), author);
    const char *email = sw_fmt("%.*s", (int)(close - open - 1), open + 1);
    return !setenv("GIT_AUTHOR_NAME", name, 1) && !setenv("GIT_AUTHOR_EMAIL", email, 1) &&
           !setenv("GIT_COMMITTER_NAME", name, 1) && !setenv("GIT_COMMITTER_EMAIL", email, 1);
}

static int cmd_publish(const char *opt_dir, int argc, char **argv) {
    const char *onto = NULL, *author = NULL, *message = NULL;
    bool push = false, as_json = false, usage = false;
    StrBuf ids = {0};
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("Usage: agenticket publish <id>[,<id>...] [--onto REMOTE/BRANCH] [--author \"Name <email>\"]\n"
                   "                          [--message SUBJECT] [--push] [--json]\n\n"
                   "Commit the store's current records of these tickets and their TICKETS.md rows\n"
                   "onto the fetched upstream branch, without touching any checkout. The target is\n"
                   "--onto, else the upstream of the store checkout's branch. --push pushes the\n"
                   "commit fast-forward only and rebuilds it when the branch moved (3 attempts).\n"
                   "--author sets both author and committer.\n");
            sb_free(&ids);
            return 0;
        } else if (!strcmp(argv[i], "--dir") && i + 1 < argc) {
            opt_dir = argv[++i];
        } else if (!strcmp(argv[i], "--onto") && i + 1 < argc) {
            onto = argv[++i];
        } else if (!strcmp(argv[i], "--author") && i + 1 < argc) {
            author = argv[++i];
        } else if ((!strcmp(argv[i], "--message") || !strcmp(argv[i], "-m")) && i + 1 < argc) {
            message = argv[++i];
        } else if (!strcmp(argv[i], "--push")) {
            push = true;
        } else if (!strcmp(argv[i], "--json")) {
            as_json = true;
        } else if (argv[i][0] != '-') {
            if (ids.len) sb_append_char(&ids, ',');
            sb_append(&ids, argv[i]);
        } else {
            usage = true;
        }
    }

    Publish p;
    memset(&p, 0, sizeof(p));
    p.quiet = as_json;
    size_t max = 1;
    for (size_t i = 0; i < ids.len; i++) max += ids.data[i] == ',';
    p.tickets = sw_keep(calloc(max, sizeof(PubTicket)));
    for (const char *s = ids.data ? ids.data : ""; *s && !usage;) {
        size_t len = strcspn(s, ",");
        const char *id = sw_fmt("%.*s", (int)len, s);
        bool seen = false;
        for (size_t i = 0; i < p.count; i++) seen = seen || !strcmp(p.tickets[i].id, id);
        if (!is_valid_id(id)) usage = true;
        else if (!seen) p.tickets[p.count++].id = id;
        s += len + (s[len] == ',');
    }
    sb_free(&ids);
    if (usage || !p.count || (message && !*message)) {
        print_error(as_json, "usage: agenticket publish <id>[,<id>...] [--onto REMOTE/BRANCH] "
                             "[--author \"Name <email>\"] [--message SUBJECT] [--push] [--json]");
        return 1;
    }
    if (author && !pub_author(author)) {
        print_error(as_json, "--author must look like \"Name <email>\"");
        return 1;
    }

    char dir[MAX_PATH_BUF];
    bool existed = false;
    if (!resolve_tickets_dir(opt_dir, false, dir, sizeof(dir), &existed) || !existed) {
        print_error(as_json, "no .tickets directory found");
        return 1;
    }
    p.store = dir;
    if (!pub_locate(&p) || !pub_target(&p, onto)) {
        print_error(as_json, p.error);
        return 1;
    }

    time_t now = time(NULL);
    char host[MAX_SMALL_LEN];
    get_local_host_id(host, sizeof(host));
    StrBuf names = {0};
    bool ok = true;
    for (size_t i = 0; i < p.count; i++) {
        ok = ok && pub_snapshot(&p, &p.tickets[i], now, host);
        if (i) sb_append(&names, ", ");
        sb_append(&names, p.tickets[i].id);
    }
    const char *subject = message ? message : sw_fmt("chore(tickets): publish %s", names.data);
    ok = ok && pub_run(&p, push, subject);
    pub_report(&p, ok, push, as_json, names.data);
    sb_free(&names);
    return ok ? 0 : 1;
}

/* ============================================================================
 * Pushing a branch to every push URL under one lock
 * ============================================================================ */

static void push_report(const Pusher *u, bool ok, bool as_json, const char *commit, bool behind) {
    bool pushed = false, up_to_date = u->count > 0;
    for (size_t i = 0; i < u->count; i++) {
        const PushUrl *x = &u->urls[i];
        pushed = pushed || (commit && !strcmp(x->result, "pushed"));
        up_to_date = up_to_date && commit && x->before && !strcmp(x->before, commit);
    }
    if (!as_json) {
        if (!ok) fprintf(stderr, "agenticket: %s\n", u->error);
        else if (pushed)
            printf("Pushed %s to %s (%lu push URL%s)\n", push_short(commit), u->target, (unsigned long)u->count,
                   u->count == 1 ? "" : "s");
        else if (u->count == 1)
            printf("%s is already at %s on its push URL\n", u->target, push_short(commit));
        else
            printf("%s is already at %s on all %lu push URLs\n", u->target, push_short(commit),
                   (unsigned long)u->count);
        return;
    }
    StrBuf sb = {0};
    sb_append(&sb, ok ? "{\"ok\":true" : "{\"ok\":false");
    if (!ok) pub_json_field(&sb, "error", u->error);
    pub_json_field(&sb, "target", u->target);
    pub_json_field(&sb, "commit", commit);
    pub_json_field(&sb, "tip", u->tip);
    sb_append(&sb, pushed ? ",\"pushed\":true" : ",\"pushed\":false");
    sb_append(&sb, up_to_date ? ",\"up_to_date\":true" : ",\"up_to_date\":false");
    sb_append(&sb, behind ? ",\"behind\":true" : ",\"behind\":false");
    sb_append(&sb, u->diverged ? ",\"diverged\":true" : ",\"diverged\":false");
    sb_append(&sb, ",\"urls\":[");
    for (size_t i = 0; i < u->count; i++) {
        const PushUrl *x = &u->urls[i];
        sb_append(&sb, i ? ",{\"url\":" : "{\"url\":");
        sb_append_json_str(&sb, x->shown);
        pub_json_field(&sb, "before", x->before && *x->before ? x->before : NULL);
        pub_json_field(&sb, "after", x->after && *x->after ? x->after : NULL);
        pub_json_field(&sb, "result", x->result);
        sb_append_char(&sb, '}');
    }
    sb_append_char(&sb, ']');
    const char **failed = sw_keep(calloc(u->count + 1, sizeof(*failed)));
    pub_json_list(&sb, "failed_urls", failed, push_missing(u, commit, failed));
    sb_append(&sb, sw_fmt(",\"lock_wait_ms\":%ld}\n", u->lock_wait_ms));
    fputs(sb.data, ok ? stdout : stderr);
    sb_free(&sb);
}

/* Steps after the lock is held: read every tip, refuse diverged URLs, catch
 * lagging URLs up and refuse a commit that is behind, else push it. */
static bool push_run(Pusher *u, const char *commit, bool *behind) {
    if (!push_tips(u)) return false;
    const char *tip = u->tip;
    if (tip && strcmp(tip, commit) && !push_ancestor(u, tip, commit)) {
        *behind = true;
        push_send(u, tip, "caught_up");
        push_track(u, tip);
        return push_fail(u, "behind: %s is at %s, which %s does not contain; nothing was pushed. %s and push again",
                         u->target, push_short(tip), push_short(commit),
                         u->named ? sw_fmt("Rebase onto %s (git rebase %s)", u->target, u->target)
                                  : sw_fmt("Fetch %s and rebase onto it", push_short(tip)));
    }
    push_send(u, commit, "pushed");
    bool all = true;
    for (size_t i = 0; i < u->count; i++) all = all && u->urls[i].after && !strcmp(u->urls[i].after, commit);
    if (all) {
        push_track(u, commit);
        return true;
    }
    StrBuf list = {0};
    push_list_failures(u, commit, &list);
    push_fail(u, "%s did not reach every push URL of %s: %s", push_short(commit), u->target, list.data);
    sb_free(&list);
    return false;
}

/* Guard plain git pushes of the given branches with a pre-push hook in the
 * repository's hooks directory, shared by its linked worktrees. */
static int push_install_hook(const char **branches, size_t count, bool as_json) {
    for (size_t i = 0; i < count; i++) {
        if (!strncmp(branches[i], "refs/heads/", 11)) branches[i] += 11;
        if (!*branches[i] || !sw_capture(NULL, SW_ARGS("git", "check-ref-format",
                                                       sw_fmt("refs/heads/%s", branches[i])), true)) {
            print_error(as_json, sw_fmt("invalid branch name: %s", branches[i]));
            return 1;
        }
    }
    const char *hooks = sw_capture(NULL, SW_ARGS("git", "rev-parse", "--path-format=absolute", "--git-path", "hooks"),
                                   true);
    if (!hooks || !*hooks) {
        print_error(as_json, "not inside a Git repository");
        return 1;
    }
    const char *path = sw_fmt("%s/pre-push", hooks);
    struct stat st;
    if (lstat(path, &st) == 0) {
        StrBuf old = {0};
        bool ours = read_entire_file(path, &old) && old.data && strstr(old.data, "\n" PUSH_MARKER "\n");
        sb_free(&old);
        if (!ours) {
            print_error(as_json, sw_fmt("a pre-push hook that agenticket did not write already exists at %s; "
                                        "it was left unchanged", path));
            return 1;
        }
    }
    StrBuf script = {0}, patterns = {0};
    for (size_t i = 0; i < count; i++) {
        StrBuf word = {0};
        sw_quote(&word, sw_fmt("refs/heads/%s", branches[i]));
        if (i) sb_append(&patterns, " |");
        sb_append(&patterns, word.data);
        sb_free(&word);
    }
    sb_append(&script,
              "#!/bin/sh\n"
              PUSH_MARKER "\n"
              "# Written by agenticket push --install-hook. Guarded branches are pushed with\n"
              "# agenticket push, which holds one lock across all push URLs and never forces.\n"
              "if [ -n \"${AGENTICKET_PUSH+set}\" ]; then\n"
              "    exit 0\n"
              "fi\n"
              "status=0\n"
              "while read -r local_ref local_sha remote_ref remote_sha; do\n"
              "    case \"$remote_ref\" in\n"
              "   ");
    sb_append(&script, patterns.data);
    sb_append(&script,
              ")\n"
              "        branch=${remote_ref#refs/heads/}\n"
              "        echo \"agenticket: push $branch with: agenticket push $1 HEAD:$branch\" >&2\n"
              "        echo \"agenticket: it holds one lock across all push URLs and never forces\" >&2\n"
              "        status=1\n"
              "        ;;\n"
              "    esac\n"
              "done\n"
              "exit $status\n");
    sb_free(&patterns);
    bool ok = ensure_dir(hooks) && write_file_atomic_mode(path, script.data, script.len, 0755) &&
              chmod(path, 0755) == 0;
    sb_free(&script);
    if (!ok) {
        print_error(as_json, sw_fmt("could not write %s: %s", path, strerror(errno)));
        return 1;
    }
    if (as_json) {
        StrBuf sb = {0};
        sb_append(&sb, "{\"ok\":true");
        pub_json_field(&sb, "hook", path);
        pub_json_list(&sb, "branches", branches, count);
        sb_append(&sb, "}\n");
        fputs(sb.data, stdout);
        sb_free(&sb);
    } else {
        StrBuf names = {0};
        for (size_t i = 0; i < count; i++) {
            if (i) sb_append(&names, ", ");
            sb_append(&names, branches[i]);
        }
        printf("Installed the agenticket push guard for %s at %s\n", names.data, path);
        sb_free(&names);
    }
    return 0;
}

static int cmd_push(int argc, char **argv) {
    static const char usage_text[] =
        "usage: agenticket push [-C PATH] <remote> [<src>:]<branch> [--wait SECONDS] [--json] | "
        "agenticket push [-C PATH] --install-hook [--branch BRANCH]... [--json]";
    const char *dir = NULL, *remote = NULL, *spec = NULL;
    const char **branches = sw_keep(calloc((size_t)argc + 1, sizeof(*branches)));
    size_t nbranches = 0;
    double wait = PUSH_WAIT_SEC;
    bool as_json = false, install = false, usage = false;
    for (int i = 0; i < argc; i++) {
        char *end = NULL;
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("Usage: agenticket push [-C PATH] <remote> [<src>:]<branch> [--wait SECONDS] [--json]\n"
                   "       agenticket push [-C PATH] --install-hook [--branch BRANCH]... [--json]\n\n"
                   "Push a commit (<src>, default the local <branch>) to every push URL of <remote>\n"
                   "while holding one lock per repository, shared by its linked worktrees (wait up\n"
                   "to --wait seconds, default 600). It reads every URL's tip first and pushes\n"
                   "fast-forward only, never forced. A commit that does not contain the newest tip\n"
                   "is refused as behind after lagging URLs are brought up to that tip; rebase onto\n"
                   "<remote>/<branch> and push again. Diverged URLs are reported and left alone.\n"
                   "--install-hook writes a pre-push hook that refuses plain git pushes of the\n"
                   "--branch branches (default main).\n");
            return 0;
        } else if (!strcmp(argv[i], "-C") && i + 1 < argc) {
            dir = argv[++i];
        } else if (!strcmp(argv[i], "--wait") && i + 1 < argc) {
            errno = 0;
            wait = strtod(argv[++i], &end);
            if (errno || end == argv[i] || *end || !(wait >= 0) || wait > 604800) usage = true;
        } else if (!strcmp(argv[i], "--json")) {
            as_json = true;
        } else if (!strcmp(argv[i], "--install-hook")) {
            install = true;
        } else if (!strcmp(argv[i], "--branch") && i + 1 < argc) {
            branches[nbranches++] = argv[++i];
        } else if (argv[i][0] != '-' && !remote) {
            remote = argv[i];
        } else if (argv[i][0] != '-' && !spec) {
            spec = argv[i];
        } else {
            usage = true;
        }
    }
    if (usage || (install ? remote != NULL : !remote || !spec || nbranches)) {
        print_error(as_json, usage_text);
        return 1;
    }
    if (dir && chdir(dir)) {
        print_error(as_json, sw_fmt("cannot change to %s: %s", dir, strerror(errno)));
        return 1;
    }
    if (install) {
        if (!nbranches) branches[nbranches++] = "main";
        return push_install_hook(branches, nbranches, as_json);
    }
    if (spec[0] == '+') {
        print_error(as_json, "agenticket push never forces; drop the leading '+'");
        return 1;
    }
    const char *colon = strchr(spec, ':');
    const char *src = colon ? sw_fmt("%.*s", (int)(colon - spec), spec) : NULL;
    const char *branch = colon ? colon + 1 : spec;
    if (src && !*src) {
        print_error(as_json, "agenticket push does not delete branches");
        return 1;
    }
    if (!strncmp(branch, "refs/heads/", 11)) branch += 11;
    else if (!strncmp(branch, "refs/", 5)) {
        print_error(as_json, "agenticket push only pushes branches; tags and other refs are not supported");
        return 1;
    }
    if (!*branch || !sw_capture(NULL, SW_ARGS("git", "check-ref-format", sw_fmt("refs/heads/%s", branch)), true)) {
        print_error(as_json, sw_fmt("invalid branch name: %s", branch));
        return 1;
    }
    const char *source = src ? src : sw_fmt("refs/heads/%s", branch);
    const char *commit = sw_capture(NULL, SW_ARGS("git", "rev-parse", "--verify", "--quiet", "--end-of-options",
                                                  sw_fmt("%s^{commit}", source)), true);
    if (!commit || !*commit) {
        print_error(as_json, sw_fmt("not a commit: %s", src ? src : branch));
        return 1;
    }

    Pusher u;
    memset(&u, 0, sizeof(u));
    bool behind = false;
    bool ok = push_setup(&u, NULL, remote, branch, as_json) && push_lock(&u, wait) && push_run(&u, commit, &behind);
    push_unlock(&u);
    push_report(&u, ok, as_json, commit, behind);
    return ok ? 0 : 1;
}

/* The same ID with two different histories needs review. Compare the
 * parsed append-only log, including when a body contains a Log heading. */
static bool sync_extends(const char *id, const char *local, const char *upstream) {
    Ticket a, b;
    ticket_init(&a);
    ticket_init(&b);
    bool ok = parse_ticket_content(local, id, true, &a) && parse_ticket_content(upstream, id, true, &b) &&
              b.log.len && a.log.len > b.log.len && !memcmp(a.log.data, b.log.data, b.log.len);
    ticket_free(&a);
    ticket_free(&b);
    return ok;
}

/* Keep published ticket snapshots out of the way of the fast-forward. A
 * worker can have published the file, then changed it again (e.g. a lease).
 * Set only the overlapping entries of the private index to the incoming
 * blobs. Git's two-tree merge then leaves those working files in place.
 * Clean records and new upstream files are checked out normally. */
static bool sync_snapshots(const char *root, const char *head, const char *tip) {
    StrBuf dirty = {0}, changed = {0}, keep = {0};
    bool ok = !sw_run_io(root, SW_ARGS("git", "ls-files", "-z", "--modified", "--others",
                                        "--exclude-standard", "--", ".tickets", "TICKETS.md"), &dirty, true) &&
              !sw_run_io(root, SW_ARGS("git", "diff", "-z", "--name-only", "--no-renames", head, tip,
                                        "--", ".tickets", "TICKETS.md"), &changed, true);
    for (size_t i = 0; ok && i < changed.len;) {
        const char *path = changed.data + i;
        i += strlen(path) + 1;
        if (!strcmp(path, ".tickets/.lock") || !strcmp(path, ".tickets")) {
            ok = false;
            break;
        }
        bool overview = !strcmp(path, "TICKETS.md");
        size_t len = strlen(path);
        const char *id = NULL;
        if (!overview) {
            if (len <= 12 || strncmp(path, ".tickets/", 9) || strcmp(path + len - 3, ".md")) continue;
            id = sw_fmt("%.*s", (int)len - 12, path + 9);
            if (!is_valid_id(id)) continue;
        }
        bool modified = false;
        for (size_t j = 0; j < dirty.len; j += strlen(dirty.data + j) + 1)
            if (!strcmp(path, dirty.data + j)) { modified = true; break; }
        if (!modified) {
            /* Even a clean, committed claim can still be live. */
            if (id) {
                Ticket t;
                if (load_ticket_file(sw_fmt("%s/.tickets", root), id, false, &t) && t.status == STATUS_IN_PROGRESS)
                    ok = false;
                ticket_free(&t);
            }
            continue;
        }
        struct stat st;
        const char *file = sw_fmt("%s/%s", root, path);
        if (lstat(file, &st) || !S_ISREG(st.st_mode)) { ok = false; break; }
        const char *entry = sw_capture(root, SW_ARGS("git", "ls-tree", tip, "--", path), true);
        if (!entry || strncmp(entry, "100644 blob ", 12)) { ok = false; break; }
        if (!overview) {
            /* A different history for the same ID needs human review. */
            StrBuf local = {0}, remote = {0};
            ok = read_entire_file(file, &local) && local.len &&
                 !sw_run_io(root, SW_ARGS("git", "show", sw_fmt("%s:%s", tip, path)), &remote, true) && remote.len;
            if (ok && (local.len != remote.len || memcmp(local.data, remote.data, local.len)))
                ok = sync_extends(id, local.data, remote.data);
            sb_free(&local);
            sb_free(&remote);
        }
        sb_append_mem(&keep, path, len + 1);
    }
    if (ok && keep.len)
        ok = !sw_run_input(root, SW_ARGS("git", "restore", "--staged", sw_fmt("--source=%s", tip),
                                         "--pathspec-from-file=-", "--pathspec-file-nul"), &keep, NULL, true);
    sb_free(&keep);
    sb_free(&changed);
    sb_free(&dirty);
    return ok;
}

static bool sync_same_branch(const char *root, const char *branch, const char *head) {
    return sw_matches(sw_capture(root, SW_ARGS("git", "branch", "--show-current"), true), branch) &&
           sw_matches(sw_capture(root, SW_ARGS("git", "rev-parse", "--verify", "HEAD"), true), head);
}

/* Serialize against pushes, ticket writers and other Git index writers, in
 * that order. Never expose the temporary ticket entries on a refused merge. */
static const char *sync_advance(const char *root, const char *branch, const char *head, const char *tip) {
    if (getenv("GIT_INDEX_FILE")) return "custom Git index";
    const char *dir = sw_capture(root, SW_ARGS("git", "rev-parse", "--absolute-git-dir"), true);
    if (!dir || !*dir) return "missing Git directory";
    const char *busy[] = {"MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "rebase-apply",
                          "rebase-merge", "sequencer", "BISECT_LOG", "index.lock", NULL};
    for (int i = 0; busy[i]; i++)
        if (!access(sw_fmt("%s/%s", dir, busy[i]), F_OK)) return "Git operation in progress";
    const char *store = sw_fmt("%s/.tickets", root);
    struct stat st;
    int fd = -1;
    bool primary = !strcmp(dir, sw_fmt("%s/.git", root));
    if (primary && !lstat(store, &st)) {
        if (!S_ISDIR(st.st_mode) || (fd = store_lock(store, false)) < 0) return "ticket store busy";
    } else if (primary && errno != ENOENT) return "cannot check ticket store";
    const char *index = sw_fmt("%s/index", dir), *lock = sw_fmt("%s.lock", index);
    const char *reason = "cannot lock Git index";
    /* Keep an interrupt from stranding the new index between Git's
     * fast-forward and rename. Keep the network fetch outside this window. */
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGQUIT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGHUP);
    sigprocmask(SIG_BLOCK, &mask, &old);
    int tmp = open(lock, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (tmp >= 0) {
        StrBuf data = {0};
        bool copied = read_entire_file(index, &data) && data.len && sw_transfer(tmp, data.data, data.len, true);
        sb_free(&data);
        if (close(tmp)) copied = false;
        bool advanced = false;
        if (copied && !setenv("GIT_INDEX_FILE", lock, 1)) {
            if (!sync_same_branch(root, branch, head)) reason = "checkout changed";
            else if (sw_run_io(root, SW_ARGS("git", "diff", "--cached", "--quiet", head, "--"), NULL, true))
                reason = "staged changes";
            else if (primary && !sync_snapshots(root, head, tip)) reason = "ticket changes need review";
            else {
                int rc = sw_run_io(root, SW_ARGS("git", "merge", "--ff-only", "--no-autostash",
                                   "--no-overwrite-ignore", "--no-stat", "--no-edit", "--no-squash", tip), NULL, true);
                reason = "Git refused fast-forward (check local changes)";
                if (sync_same_branch(root, branch, tip)) {
                    reason = rc ? "check Git merge result" : NULL;
                    advanced = true;
                    if (rename(lock, index)) reason = "HEAD advanced but index install failed, inspect index.lock";
                }
            }
            unsetenv("GIT_INDEX_FILE");
        }
        if (!advanced) unlink(lock);
    }
    release_lock(fd);
    sigprocmask(SIG_SETMASK, &old, NULL);
    return reason;
}

/* Resolve the launch branch, never a hard-coded origin/main or the branch
 * checked out in a different worktree. Every dispatch batch gets one SHA. */
static SyncResult sync_resolve(const char *root, const char *branch, bool advance) {
    const char *head = sw_capture(root, SW_ARGS("git", "rev-parse", "--verify", "HEAD^{commit}"), true);
    if (!head || !sync_same_branch(root, branch, head))
        return (SyncResult){.status = "launch branch changed or has no commit"};
    const char *remote = sw_capture(root, SW_ARGS("git", "config", "--get", sw_fmt("branch.%s.remote", branch)), true);
    const char *merge = sw_capture(root, SW_ARGS("git", "config", "--get", sw_fmt("branch.%s.merge", branch)), true);
    if (!*branch || (!remote && !merge))
        return (SyncResult){.base = head, .status = sw_fmt("local %.10s (no upstream)", head)};
    if (!remote || !*remote || *remote == '-' || !merge || strncmp(merge, "refs/heads/", 11) ||
        sw_run_io(root, SW_ARGS("git", "check-ref-format", merge), NULL, true))
        return (SyncResult){.status = "invalid upstream configuration"};
    const char *target = sw_fmt("%s/%s", remote, merge + 11);
    Pusher u = {.cwd = root};
    if (!push_lock(&u, 10)) return (SyncResult){.status = "repository push lock busy"};
    /* Another supervisor may have advanced the same checkout while we waited. */
    head = sw_capture(root, SW_ARGS("git", "rev-parse", "--verify", "HEAD^{commit}"), true);
    Publish p = {.root = root, .remote = remote, .branch = merge + 11, .target = target, .quiet = true};
    const char *tip = !strcmp(remote, ".") ?
        PUB_PROBE(&p, "rev-parse", "--verify", sw_fmt("%s^{commit}", merge)) : pub_fetch(&p);
    SyncResult r = {.tip = tip};
    if (!sync_same_branch(root, branch, head)) {
        r.status = "launch checkout changed during fetch";
    } else if (!tip) {
        r.status = sw_fmt("fetch failed for %s", target);
        if (!PUB_PROBE(&p, "rev-parse", "--verify", "@{upstream}")) r.offline_base = head;
    } else if (!strcmp(head, tip)) {
        r.base = tip;
        r.status = sw_fmt("in sync with %s %.10s", target, tip);
    } else if (push_ancestor(&u, head, tip)) {
        r.base = tip;
        const char *reason = advance ? sync_advance(root, branch, head, tip) : "base only";
        r.held = reason && advance;
        r.status = reason ? sw_fmt("behind %s %.10s (%s)", target, tip, reason)
                          : sw_fmt("advanced to %s %.10s", target, tip);
        if (!sync_same_branch(root, branch, reason ? head : tip)) {
            r.base = NULL;
            r.status = sw_fmt("check checkout after fast-forward (%s)", reason ? reason : "branch moved");
        }
    } else if (push_ancestor(&u, tip, head)) {
        r.base = head;
        r.status = sw_fmt("local %.10s ahead of %s", head, target);
    } else {
        r.status = sw_fmt("diverged from %s %.10s", target, tip);
    }
    push_unlock(&u);
    return r;
}

static int cmd_sync(int argc, char **argv) {
    bool base_only = false, json = false;
    const char *usage = "usage: agenticket sync [--base-only] [--json]";
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            printf("%s\n\nFetch the current branch's upstream and fast-forward when safe.\n"
                   "--base-only prints the integration commit without updating the checkout.\n", usage);
            return 0;
        }
        if (!strcmp(argv[i], "--json")) json = true;
        else if (!strcmp(argv[i], "--base-only")) base_only = true;
        else { print_error(json, usage); return 2; }
    }
    const char *root = sw_capture(NULL, SW_ARGS("git", "rev-parse", "--show-toplevel"), true);
    const char *branch = root ? sw_capture(root, SW_ARGS("git", "branch", "--show-current"), true) : NULL;
    if (!branch) { print_error(json, "no Git checkout"); return 1; }
    SyncResult r = sync_resolve(root, branch, !base_only);
    bool ok = r.base && !r.held;
    if (json) {
        StrBuf out = {0};
        sb_append(&out, ok ? "{\"ok\":true" : "{\"ok\":false");
        pub_json_field(&out, "branch", branch);
        pub_json_field(&out, "base", r.base);
        pub_json_field(&out, "tip", r.tip);
        pub_json_field(&out, ok ? "status" : "error", r.status);
        sb_append(&out, "}\n");
        fputs(out.data, ok ? stdout : stderr);
        sb_free(&out);
    } else if (base_only && ok) puts(r.base);
    else fprintf(ok ? stdout : stderr, "%s: %s\n", *branch ? branch : "HEAD", r.status);
    return ok ? 0 : 1;
}

/* ============================================================================
 * Main Entry Point
 * ============================================================================ */

static int run_cli(int argc, char **argv) {
    const char *opt_dir = NULL;
    int i = 1;

    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            opt_dir = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("agenticket %s\n", AGENTICKET_VERSION);
            return 0;
        } else {
            break;
        }
    }

    if (i >= argc) {
        print_usage();
        return 1;
    }

    const char *cmd = argv[i];
    int sub_argc    = argc - i - 1;
    char **sub_argv = argv + i + 1;

    if (strcmp(cmd, "sync") == 0) {
        int rc = cmd_sync(sub_argc, sub_argv);
        sw_clear(NULL);
        return rc;
    }
    if (strcmp(cmd, "swarm") == 0) {
        int rc = cmd_swarm(argv[0], opt_dir, sub_argc, sub_argv);
        sw_clear(NULL);
        return rc;
    }
    if (strcmp(cmd, "init") == 0)      return cmd_init(opt_dir, sub_argc, sub_argv);
    if (strcmp(cmd, "add") == 0)       return cmd_add(opt_dir, sub_argc, sub_argv);
    if (strcmp(cmd, "list") == 0 || strcmp(cmd, "ls") == 0)
                                       return cmd_list(opt_dir, sub_argc, sub_argv);
    if (strcmp(cmd, "show") == 0 || strcmp(cmd, "deps") == 0)
                                       return cmd_show(opt_dir, sub_argc, sub_argv, strcmp(cmd, "deps") == 0);
    if (strcmp(cmd, "claim") == 0)     return cmd_claim(opt_dir, sub_argc, sub_argv, NULL, QUEUE_CODE);
    if (strcmp(cmd, "workspace") == 0) return cmd_workspace(opt_dir, sub_argc, sub_argv);
    if (strcmp(cmd, "heartbeat") == 0 || strcmp(cmd, "renew") == 0)
                                       return cmd_heartbeat(opt_dir, sub_argc, sub_argv);
    if (strcmp(cmd, "release") == 0)   return cmd_transition(opt_dir, TRANS_RELEASE, sub_argc, sub_argv);
    if (strcmp(cmd, "done") == 0 || strcmp(cmd, "close") == 0)
                                       return cmd_transition(opt_dir, TRANS_DONE, sub_argc, sub_argv);
    if (strcmp(cmd, "cancel") == 0)    return cmd_transition(opt_dir, TRANS_CANCEL, sub_argc, sub_argv);
    if (strcmp(cmd, "reopen") == 0)    return cmd_transition(opt_dir, TRANS_REOPEN, sub_argc, sub_argv);
    if (strcmp(cmd, "update") == 0)    return cmd_update(opt_dir, sub_argc, sub_argv);
    if (strcmp(cmd, "comment") == 0)   return cmd_comment(opt_dir, sub_argc, sub_argv);
    if (strcmp(cmd, "reap") == 0)      return cmd_reap(opt_dir, sub_argc, sub_argv);
    if (strcmp(cmd, "stats") == 0)     return cmd_stats(opt_dir, sub_argc, sub_argv);
    if (strcmp(cmd, "publish") == 0) {
        int rc = cmd_publish(opt_dir, sub_argc, sub_argv);
        sw_clear(NULL);
        return rc;
    }
    if (strcmp(cmd, "push") == 0) {
        int rc = cmd_push(sub_argc, sub_argv);
        sw_clear(NULL);
        return rc;
    }
    if (strcmp(cmd, "version") == 0)   { printf("agenticket %s\n", AGENTICKET_VERSION); return 0; }
    if (strcmp(cmd, "help") == 0)      { print_usage(); return 0; }

    fprintf(stderr, "agenticket: unknown command '%s' (run 'agenticket --help')\n", cmd);
    return 1;
}

int main(int argc, char **argv) {
    int rc = run_cli(argc, argv);
    return rc == 0 && durability_unconfirmed ? 3 : rc;
}
