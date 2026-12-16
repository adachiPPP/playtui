#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define MAX_BARS 128
#define MAX_LYRIC_LINES 256
#define MAX_LYRIC_LEN 256
#define MAX_WORDS_PER_LINE 64

typedef struct {
    char protocol[32];
    int show_lyrics;
    int has_protocol_arg;
} app_cfg_t;

typedef struct {
    double start_sec;
    char text[64];
    int space_before;
} lyric_word_t;

typedef struct {
    double time_sec;
    double end_sec;
    char text[MAX_LYRIC_LEN];
    lyric_word_t words[MAX_WORDS_PER_LINE];
    int word_count;
} lyric_line_t;

static struct termios orig_termios;
static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t resized = 1;

static void handle_sig(int sig) {
    if (sig == SIGWINCH) {
        resized = 1;
    } else {
        running = 0;
    }
}

static void cleanup(void) {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
    printf("\x1b_Ga=d,d=a\x1b\\\x1b[?25h\x1b[?1049l");
    fflush(stdout);
}

static void init_term(void) {
    tcgetattr(STDIN_FILENO, &orig_termios);
    atexit(cleanup);

    struct termios raw = orig_termios;
    raw.c_lflag &= ~(ECHO | ICANON | ISIG);
    raw.c_iflag &= ~(IXON | ICRNL);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);

    printf("\x1b[?1049h\x1b[?25l\x1b[2J");
    fflush(stdout);
}

static void trim_ws(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                       s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t') {
        i++;
    }
    if (i > 0) {
        memmove(s, s + i, strlen(s + i) + 1);
    }
}

static void strip_quotes(char *s) {
    trim_ws(s);
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') ||
                     (s[0] == '\'' && s[len - 1] == '\''))) {
        s[len - 1] = '\0';
        memmove(s, s + 1, len - 1);
    }
    trim_ws(s);
}

static void get_config_dir(char *dir, size_t len) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        snprintf(dir, len, "%.900s/playtui", xdg);
    } else {
        const char *home = getenv("HOME");
        if (!home || !home[0]) home = "/tmp";
        snprintf(dir, len, "%.900s/.config/playtui", home);
    }
}

static void ensure_config_dir(const char *dir) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%.1020s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void load_config(app_cfg_t *cfg) {
    snprintf(cfg->protocol, sizeof(cfg->protocol), "auto");
    cfg->show_lyrics = 0;

    char dir[512], path[1024];
    get_config_dir(dir, sizeof(dir));
    snprintf(path, sizeof(path), "%.500s/config.toml", dir);

    FILE *fp = fopen(path, "r");
    if (!fp) return;

    char section[128] = "";
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        trim_ws(line);
        if (!line[0]) continue;

        if (line[0] == '[') {
            char *end = strchr(line, ']');
            if (end) {
                *end = '\0';
                snprintf(section, sizeof(section), "%.120s", line + 1);
                trim_ws(section);
            }
            continue;
        }

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_ws(key);
        strip_quotes(val);

        if (strcmp(section, "picture-thing") == 0 && strcmp(key, "protocol") == 0) {
            if (val[0]) {
                snprintf(cfg->protocol, sizeof(cfg->protocol), "%.30s", val);
            }
        } else if (strcmp(key, "lyrics") == 0 || strcmp(key, "show_lyrics") == 0 ||
                   strcmp(key, "enabled") == 0) {
            if (strcmp(val, "true") == 0 || strcmp(val, "1") == 0) {
                cfg->show_lyrics = 1;
            } else if (strcmp(val, "false") == 0 || strcmp(val, "0") == 0) {
                cfg->show_lyrics = 0;
            }
        }
    }
    fclose(fp);
}

static void save_config(const app_cfg_t *cfg) {
    char dir[512], path[1024];
    get_config_dir(dir, sizeof(dir));
    ensure_config_dir(dir);
    snprintf(path, sizeof(path), "%.500s/config.toml", dir);

    FILE *fp = fopen(path, "w");
    if (!fp) return;

    fprintf(fp,
            "[picture-thing]\n"
            "protocol = \"%s\"\n\n"
            "[lyrics]\n"
            "enabled = %s\n",
            cfg->protocol,
            cfg->show_lyrics ? "true" : "false");
    fclose(fp);
}

static int run_cmd(const char *cmd, char *out, size_t max_len) {
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    size_t total = 0;
    while (total + 1 < max_len) {
        size_t n = fread(out + total, 1, max_len - 1 - total, fp);
        if (n == 0) break;
        total += n;
    }
    out[total] = '\0';
    int status = pclose(fp);
    while (total > 0 && (out[total - 1] == '\n' || out[total - 1] == '\r')) {
        out[--total] = '\0';
    }
    return status;
}

static void build_chafa_fmt(const char *proto, char *fmt_buf, size_t len) {
    if (strcmp(proto, "kitty") == 0) {
        snprintf(fmt_buf, len, "-f kitty");
    } else if (strcmp(proto, "sixel") == 0) {
        snprintf(fmt_buf, len, "-f sixels");
    } else if (strcmp(proto, "icat") == 0) {
        snprintf(fmt_buf, len, "-f iterm");
    } else {
        if (len > 0) fmt_buf[0] = '\0';
    }
}

static void render_cover(const char *url, const char *proto, int cols, int rows, char **art_buf) {
    free(*art_buf);
    *art_buf = NULL;

    if (!url || !url[0]) return;

    char fmt_arg[64];
    build_chafa_fmt(proto, fmt_arg, sizeof(fmt_arg));

    char cmd[2048];
    if (strncmp(url, "file://", 7) == 0) {
        snprintf(cmd, sizeof(cmd),
                 "chafa %s -s %dx%d -- '%.1000s' 2>/dev/null",
                 fmt_arg, cols, rows, url + 7);
    } else if (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0) {
        snprintf(cmd, sizeof(cmd),
                 "curl -fsSL -- '%.1000s' 2>/dev/null | chafa %s -s %dx%d - 2>/dev/null",
                 url, fmt_arg, cols, rows);
    } else {
        return;
    }

    FILE *fp = popen(cmd, "r");
    if (!fp) return;

    size_t cap = 65536;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        pclose(fp);
        return;
    }

    for (;;) {
        if (len + 4096 >= cap) {
            cap *= 2;
            char *tmp = realloc(buf, cap);
            if (!tmp) break;
            buf = tmp;
        }
        size_t n = fread(buf + len, 1, cap - len - 1, fp);
        if (n == 0) break;
        len += n;
    }
    buf[len] = '\0';
    pclose(fp);
    *art_buf = buf;
}

static void url_encode(const char *src, char *dst, size_t dst_len) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 4 < dst_len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[j++] = (char)c;
        } else if (c == ' ') {
            dst[j++] = '+';
        } else {
            dst[j++] = '%';
            dst[j++] = hex[(c >> 4) & 0x0F];
            dst[j++] = hex[c & 0x0F];
        }
    }
    dst[j] = '\0';
}

static void unescape_json_str(const char *src, char *dst, size_t dst_len) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_len; i++) {
        if (src[i] == '\\' && src[i + 1]) {
            i++;
            if (src[i] == 'n') dst[j++] = '\n';
            else if (src[i] == 'r') dst[j++] = '\r';
            else if (src[i] == 't') dst[j++] = '\t';
            else dst[j++] = src[i];
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

static int extract_json_field(const char *json, const char *key, char *out, size_t out_len) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%.120s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    if (*p != '"') return 0;
    p++;

    char *raw = malloc(strlen(p) + 1);
    if (!raw) return 0;
    size_t r = 0;
    while (*p) {
        if (*p == '\\' && p[1]) {
            raw[r++] = *p++;
            raw[r++] = *p++;
        } else if (*p == '"') {
            break;
        } else {
            raw[r++] = *p++;
        }
    }
    raw[r] = '\0';
    unescape_json_str(raw, out, out_len);
    free(raw);
    return 1;
}

static double parse_lrc_ts(const char *tag) {
    int mm = 0, ss = 0, frac = 0, fdigits = 0;
    const char *p = tag;
    while (*p >= '0' && *p <= '9') {
        mm = mm * 10 + (*p - '0');
        p++;
    }
    if (*p != ':') return -1.0;
    p++;
    while (*p >= '0' && *p <= '9') {
        ss = ss * 10 + (*p - '0');
        p++;
    }
    if (*p == '.' || *p == ':') {
        p++;
        while (*p >= '0' && *p <= '9' && fdigits < 3) {
            frac = frac * 10 + (*p - '0');
            fdigits++;
            p++;
        }
    }
    double scale = 1.0;
    for (int i = 0; i < fdigits; i++) scale *= 10.0;
    return (double)mm * 60.0 + (double)ss + (fdigits > 0 ? (double)frac / scale : 0.0);
}

static double parse_ttml_time(const char *s) {
    if (!s || !s[0]) return -1.0;
    size_t slen = strlen(s);
    if (slen > 2 && strcmp(s + slen - 2, "ms") == 0) {
        return atof(s) / 1000.0;
    }
    if (s[slen - 1] == 's') {
        return atof(s);
    }
    int h = 0, m = 0, colons = 0;
    const char *p = s;
    for (const char *q = s; *q; q++) {
        if (*q == ':') colons++;
    }
    if (colons == 2) {
        h = atoi(p);
        p = strchr(p, ':');
        if (!p) return -1.0;
        p++;
        m = atoi(p);
        p = strchr(p, ':');
        if (!p) return -1.0;
        p++;
        return (double)h * 3600.0 + (double)m * 60.0 + atof(p);
    } else if (colons == 1) {
        m = atoi(p);
        p = strchr(p, ':');
        if (!p) return -1.0;
        p++;
        return (double)m * 60.0 + atof(p);
    }
    return atof(s);
}

static void extract_attr_val(const char *tag_start, const char *attr, char *out, size_t out_len) {
    if (out_len == 0) return;
    out[0] = '\0';
    const char *limit = strchr(tag_start, '>');
    if (!limit) limit = tag_start + strlen(tag_start);
    size_t alen = strlen(attr);

    for (const char *p = tag_start; p + alen + 1 < limit; p++) {
        if (strncmp(p, attr, alen) != 0 || p[alen] != '=') continue;
        if (p != tag_start && !isspace((unsigned char)p[-1])) continue;

        const char *v = p + alen + 1;
        char q = (*v == '"' || *v == '\'') ? *v++ : 0;
        size_t i = 0;
        while (v < limit && *v && i + 1 < out_len) {
            if (q) {
                if (*v == q) break;
            } else if (*v == ' ' || *v == '\t' || *v == '>') {
                break;
            }
            out[i++] = *v++;
        }
        out[i] = '\0';
        return;
    }
}

typedef struct {
    lyric_line_t *ll;
    size_t text_len;
    int pending_space;
    int force_next;
} lyric_builder_t;

static int byte_is_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static int word_has_non_ascii(const lyric_word_t *w) {
    for (const unsigned char *p = (const unsigned char *)w->text; *p; p++) {
        if (*p >= 0x80) return 1;
    }
    return 0;
}

static void lb_init(lyric_builder_t *lb, lyric_line_t *ll) {
    lb->ll = ll;
    lb->text_len = 0;
    lb->pending_space = 1;
    lb->force_next = 0;
    ll->text[0] = '\0';
}

static void lb_force_word(lyric_builder_t *lb) {
    lb->force_next = 1;
}

static void lb_feed_text(lyric_builder_t *lb, const char *s, double ts) {
    lyric_line_t *ll = lb->ll;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (byte_is_space(c)) {
            lb->pending_space = 1;
            if (lb->text_len > 0 && ll->text[lb->text_len - 1] != ' ' &&
                lb->text_len + 1 < MAX_LYRIC_LEN) {
                ll->text[lb->text_len++] = ' ';
            }
            continue;
        }

        if (lb->text_len + 1 < MAX_LYRIC_LEN) {
            ll->text[lb->text_len++] = (char)c;
        }

        int start_new = lb->pending_space || lb->force_next || ll->word_count == 0;
        int had_space = lb->pending_space;
        if (!start_new && c >= 0xC0 && ll->word_count > 0 &&
            word_has_non_ascii(&ll->words[ll->word_count - 1])) {
            start_new = 1;
        }

        if (start_new) {
            if (ll->word_count < MAX_WORDS_PER_LINE) {
                lyric_word_t *w = &ll->words[ll->word_count++];
                w->start_sec = ts;
                w->text[0] = '\0';
                w->space_before = (ll->word_count > 1 && had_space) ? 1 : 0;
            }
        }

        if (ll->word_count > 0) {
            lyric_word_t *w = &ll->words[ll->word_count - 1];
            size_t wl = strlen(w->text);
            if (wl + 1 < sizeof(w->text)) {
                w->text[wl] = (char)c;
                w->text[wl + 1] = '\0';
            }
        }
        lb->pending_space = 0;
        lb->force_next = 0;
    }
}

static void lb_finish(lyric_builder_t *lb) {
    lyric_line_t *ll = lb->ll;
    ll->text[lb->text_len] = '\0';
    trim_ws(ll->text);
}

static int parse_ttml_lyrics(const char *ttml, lyric_line_t *lines, int max_lines, int *has_timestamps) {
    int count = 0;
    *has_timestamps = 0;
    const char *cur = ttml;

    while (*cur && count < max_lines) {
        const char *p_open = strstr(cur, "<p");
        if (!p_open) break;
        if (p_open[2] != '\0' && p_open[2] != '>' && !byte_is_space((unsigned char)p_open[2])) {
            cur = p_open + 2;
            continue;
        }
        const char *p_tag_end = strchr(p_open, '>');
        if (!p_tag_end) break;

        const char *p_close = strstr(p_tag_end + 1, "</p>");
        if (!p_close) p_close = ttml + strlen(ttml);

        char begin_str[64], end_str[64];
        extract_attr_val(p_open, "begin", begin_str, sizeof(begin_str));
        extract_attr_val(p_open, "end", end_str, sizeof(end_str));
        double line_ts = parse_ttml_time(begin_str);
        double line_end = parse_ttml_time(end_str);

        lyric_line_t *ll = &lines[count];
        memset(ll, 0, sizeof(*ll));
        ll->time_sec = line_ts;
        ll->end_sec = line_end;
        if (line_ts >= 0.0) *has_timestamps = 1;

        lyric_builder_t lb;
        lb_init(&lb, ll);
        const char *scan = p_tag_end + 1;
        double cur_word_ts = line_ts;

        while (scan < p_close) {
            if (*scan == '<') {
                if (strncmp(scan, "<span", 5) == 0 &&
                    (scan[5] == '\0' || scan[5] == '>' || byte_is_space((unsigned char)scan[5]))) {
                    const char *sp_end = strchr(scan, '>');
                    if (!sp_end || sp_end >= p_close) break;
                    char w_begin[64];
                    extract_attr_val(scan, "begin", w_begin, sizeof(w_begin));
                    double w_ts = parse_ttml_time(w_begin);
                    if (w_ts >= 0.0) {
                        cur_word_ts = w_ts;
                        *has_timestamps = 1;
                    }
                    scan = sp_end + 1;
                } else {
                    const char *tag_end = strchr(scan, '>');
                    if (!tag_end || tag_end >= p_close) break;
                    if (strncmp(scan, "<br", 3) == 0) {
                        lb_feed_text(&lb, " ", cur_word_ts);
                    }
                    scan = tag_end + 1;
                }
            } else {
                const char *next_lt = strchr(scan, '<');
                if (!next_lt || next_lt > p_close) next_lt = p_close;
                size_t chunk_len = (size_t)(next_lt - scan);
                if (chunk_len > 0) {
                    char chunk[512];
                    if (chunk_len >= sizeof(chunk)) chunk_len = sizeof(chunk) - 1;
                    memcpy(chunk, scan, chunk_len);
                    chunk[chunk_len] = '\0';
                    lb_feed_text(&lb, chunk, cur_word_ts);
                }
                scan = next_lt;
            }
        }

        lb_finish(&lb);
        if (ll->text[0]) {
            count++;
        }
        cur = (*p_close == '\0') ? p_close : p_close + 4;
    }
    return count;
}

static int parse_lyrics_lines(const char *raw_lyrics,
                              lyric_line_t *lines,
                              int max_lines,
                              int *has_timestamps) {
    int count = 0;
    *has_timestamps = 0;
    const char *cur = raw_lyrics;
    while (*cur && count < max_lines) {
        const char *nl = strchr(cur, '\n');
        size_t slen = nl ? (size_t)(nl - cur) : strlen(cur);
        char tmp[1024];
        if (slen >= sizeof(tmp)) slen = sizeof(tmp) - 1;
        memcpy(tmp, cur, slen);
        tmp[slen] = '\0';
        if (slen > 0 && tmp[slen - 1] == '\r') tmp[slen - 1] = '\0';

        lyric_line_t *ll = &lines[count];
        memset(ll, 0, sizeof(*ll));
        ll->time_sec = -1.0;
        ll->end_sec = -1.0;

        double line_ts = -1.0;
        double cur_word_ts = -1.0;

        char *p = tmp;
        while (*p == '[') {
            char *close_b = strchr(p, ']');
            if (!close_b) break;
            *close_b = '\0';
            double ts = parse_lrc_ts(p + 1);
            if (ts >= 0.0) {
                line_ts = ts;
                cur_word_ts = ts;
                *has_timestamps = 1;
            }
            p = close_b + 1;
        }
        ll->time_sec = line_ts;

        lyric_builder_t lb;
        lb_init(&lb, ll);
        while (*p) {
            if (*p == '<') {
                char *close_a = strchr(p, '>');
                if (close_a) {
                    *close_a = '\0';
                    double w_ts = parse_lrc_ts(p + 1);
                    if (w_ts >= 0.0) {
                        cur_word_ts = w_ts;
                        *has_timestamps = 1;
                        lb_force_word(&lb);
                    }
                    p = close_a + 1;
                    continue;
                }
            }
            char *next_a = strchr(p, '<');
            size_t clen = next_a ? (size_t)(next_a - p) : strlen(p);
            if (clen > 0) {
                char chunk[512];
                if (clen >= sizeof(chunk)) clen = sizeof(chunk) - 1;
                memcpy(chunk, p, clen);
                chunk[clen] = '\0';
                lb_feed_text(&lb, chunk, cur_word_ts);
            }
            if (!next_a) break;
            p = next_a;
        }

        lb_finish(&lb);
        if (ll->text[0]) {
            count++;
        }

        if (!nl) break;
        cur = nl + 1;
    }
    return count;
}

static int try_fetch_lrc_red(const char *title, const char *artist,
                             lyric_line_t *lines, int max_lines,
                             int *has_timestamps, double track_len) {
    char t_enc[1024], a_enc[1024], cmd[4096], resp[131072];
    url_encode(title, t_enc, sizeof(t_enc));
    url_encode(artist ? artist : "", a_enc, sizeof(a_enc));

    int got_hits = 0;
    if (artist && artist[0]) {
        if (track_len > 1.0) {
            snprintf(cmd, sizeof(cmd),
                     "curl -fsSL --max-time 4 -H 'User-Agent: playtui/0.1 (https://lrc.red)' "
                     "'https://lrc.red/match.json?track=%.900s&artist=%.900s&duration=%d' 2>/dev/null",
                     t_enc, a_enc, (int)(track_len + 0.5));
        } else {
            snprintf(cmd, sizeof(cmd),
                     "curl -fsSL --max-time 4 -H 'User-Agent: playtui/0.1 (https://lrc.red)' "
                     "'https://lrc.red/match.json?track=%.900s&artist=%.900s' 2>/dev/null",
                     t_enc, a_enc);
        }
        if (run_cmd(cmd, resp, sizeof(resp)) == 0 && strstr(resp, "\"isrc\"") != NULL) {
            got_hits = 1;
        }
    }
    if (!got_hits) {
        snprintf(cmd, sizeof(cmd),
                 "curl -fsSL --max-time 4 -H 'User-Agent: playtui/0.1 (https://lrc.red)' "
                 "'https://lrc.red/search.json?q=%.900s+%.900s' 2>/dev/null",
                 t_enc, a_enc);
        if (run_cmd(cmd, resp, sizeof(resp)) != 0 || !resp[0]) {
            return 0;
        }
    }

    if (strstr(resp, "<tt") != NULL) {
        return parse_ttml_lyrics(resp, lines, max_lines, has_timestamps);
    }

    char isrc[128] = {0};
    if (!extract_json_field(resp, "isrc", isrc, sizeof(isrc)) || !isrc[0]) {
        return 0;
    }

    char isrc_enc[256], ttml[131072];
    url_encode(isrc, isrc_enc, sizeof(isrc_enc));
    snprintf(cmd, sizeof(cmd),
             "curl -fsSL --max-time 5 -H 'User-Agent: playtui/0.1 (https://lrc.red)' "
             "'https://lrc.red/s/%.250s.ttml' 2>/dev/null",
             isrc_enc);
    if (run_cmd(cmd, ttml, sizeof(ttml)) == 0 && strstr(ttml, "<tt") != NULL) {
        int n = parse_ttml_lyrics(ttml, lines, max_lines, has_timestamps);
        if (n > 0) return n;
    }

    return 0;
}

static int has_distinct_word_times(const lyric_line_t *ll) {
    if (!ll || ll->word_count < 2) return 0;
    for (int i = 1; i < ll->word_count; i++) {
        if (ll->words[i].start_sec > ll->words[0].start_sec + 0.005) {
            return 1;
        }
    }
    return 0;
}

static int lyrics_have_word_timing(const lyric_line_t *lines, int count) {
    for (int i = 0; i < count; i++) {
        if (lines[i].word_count >= 2 && has_distinct_word_times(&lines[i])) {
            return 1;
        }
    }
    return 0;
}

static void yaml_parse_scalar(const char *s, char *out, size_t out_len) {
    if (out_len == 0) return;
    out[0] = '\0';
    if (!s) return;
    while (*s == ' ' || *s == '\t') s++;
    size_t j = 0;
    if (*s == '\'') {
        s++;
        while (*s && j + 1 < out_len) {
            if (*s == '\'') {
                if (s[1] == '\'') {
                    out[j++] = '\'';
                    s += 2;
                    continue;
                }
                break;
            }
            out[j++] = *s++;
        }
    } else if (*s == '"') {
        s++;
        while (*s && j + 1 < out_len) {
            if (*s == '\\' && s[1]) {
                s++;
                if (*s == 'n') out[j++] = '\n';
                else if (*s == 'r') out[j++] = '\r';
                else if (*s == 't') out[j++] = '\t';
                else out[j++] = *s;
                s++;
            } else if (*s == '"') {
                break;
            } else {
                out[j++] = *s++;
            }
        }
    } else {
        size_t len = strlen(s);
        while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                           s[len - 1] == '\r' || s[len - 1] == '\n')) {
            len--;
        }
        if (len >= out_len) len = out_len - 1;
        memcpy(out, s, len);
        j = len;
    }
    out[j] = '\0';
}

static int parse_lyricsfile_yaml(const char *yaml, lyric_line_t *lines,
                                 int max_lines, int *has_timestamps) {
    *has_timestamps = 0;
    const char *lines_pos = strstr(yaml, "\nlines:");
    if (lines_pos) lines_pos++;
    else if (strncmp(yaml, "lines:", 6) == 0) lines_pos = yaml;
    else return 0;

    const char *p = strchr(lines_pos, '\n');
    if (!p) return 0;
    p++;

    int count = 0;
    int line_indent = 0;
    int have_line_indent = 0;
    int in_words = 0;
    lyric_line_t *cur = NULL;
    int pending_word = -1;
    int prev_word_trailing_space = 0;

    while (*p) {
        const char *line_start = p;
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        p = nl ? nl + 1 : p + len;

        char raw[1024];
        if (len >= sizeof(raw)) len = sizeof(raw) - 1;
        memcpy(raw, line_start, len);
        raw[len] = '\0';
        if (len > 0 && raw[len - 1] == '\r') raw[len - 1] = '\0';

        if (!raw[0]) continue;
        int indent = 0;
        while (raw[indent] == ' ') indent++;
        if (raw[indent] == '\t') continue;
        const char *content = raw + indent;

        if (indent == 0 && !(strncmp(content, "- text:", 7) == 0 ||
                             strncmp(content, "lines:", 6) == 0)) {
            break;
        }

        if (strncmp(content, "- text:", 7) == 0) {
            int is_line_item = !cur || !have_line_indent || indent <= line_indent;
            if (in_words && cur && have_line_indent && indent > line_indent) {
                is_line_item = 0;
            }
            if (is_line_item) {
                if (cur && cur->text[0]) count++;
                if (count >= max_lines) {
                    cur = NULL;
                    break;
                }
                cur = &lines[count];
                memset(cur, 0, sizeof(*cur));
                cur->time_sec = -1.0;
                cur->end_sec = -1.0;
                if (!have_line_indent) {
                    line_indent = indent;
                    have_line_indent = 1;
                }
                in_words = 0;
                pending_word = -1;
                prev_word_trailing_space = 0;
                yaml_parse_scalar(content + 7, cur->text, sizeof(cur->text));
                trim_ws(cur->text);
                continue;
            }

            if (cur && in_words && cur->word_count < MAX_WORDS_PER_LINE) {
                char wtext[256];
                yaml_parse_scalar(content + 7, wtext, sizeof(wtext));
                int trailing_space = 0;
                size_t wl = strlen(wtext);
                if (wl > 0 && isspace((unsigned char)wtext[wl - 1])) trailing_space = 1;
                trim_ws(wtext);
                if (!wtext[0]) continue;

                lyric_word_t *w = &cur->words[cur->word_count];
                w->start_sec = cur->time_sec;
                w->space_before = (cur->word_count > 0 && prev_word_trailing_space) ? 1 : 0;
                snprintf(w->text, sizeof(w->text), "%.60s", wtext);
                pending_word = cur->word_count;
                cur->word_count++;
                prev_word_trailing_space = trailing_space;
            }
            continue;
        }

        if (!cur) continue;

        if (strncmp(content, "words:", 6) == 0) {
            in_words = 1;
            pending_word = -1;
            continue;
        }
        if (strncmp(content, "start_ms:", 9) == 0) {
            double ts = atof(content + 9) / 1000.0;
            if (in_words && pending_word >= 0 && pending_word < cur->word_count) {
                cur->words[pending_word].start_sec = ts;
                *has_timestamps = 1;
                pending_word = -1;
            } else if (!in_words) {
                cur->time_sec = ts;
                if (ts >= 0.0) *has_timestamps = 1;
            }
            continue;
        }
        if (strncmp(content, "end_ms:", 7) == 0) {
            if (!in_words) {
                double ts = atof(content + 7) / 1000.0;
                if (ts > cur->time_sec) cur->end_sec = ts;
            }
            continue;
        }
    }

    if (cur && cur->text[0] && count < max_lines) {
        count++;
    }
    return count;
}

static int parse_lrclib_response(const char *resp, lyric_line_t *lines, int max_lines,
                                 int *has_timestamps) {
    static char lyricsfile[65536];
    if (extract_json_field(resp, "lyricsfile", lyricsfile, sizeof(lyricsfile)) &&
        strstr(lyricsfile, "lines:") != NULL) {
        int n = parse_lyricsfile_yaml(lyricsfile, lines, max_lines, has_timestamps);
        if (n > 0) {
            return n;
        }
    }

    static char raw_lyrics[65536];
    raw_lyrics[0] = '\0';
    if (!extract_json_field(resp, "syncedLyrics", raw_lyrics, sizeof(raw_lyrics)) || !raw_lyrics[0]) {
        if (!extract_json_field(resp, "plainLyrics", raw_lyrics, sizeof(raw_lyrics)) || !raw_lyrics[0]) {
            return 0;
        }
    }
    return parse_lyrics_lines(raw_lyrics, lines, max_lines, has_timestamps);
}

static int fetch_lrclib_lyrics(const char *title, const char *artist,
                               lyric_line_t *lines, int max_lines,
                               int *has_timestamps) {
    char t_enc[1024], a_enc[1024], cmd[4096];
    static char resp[131072];
    url_encode(title, t_enc, sizeof(t_enc));
    url_encode(artist ? artist : "", a_enc, sizeof(a_enc));

    snprintf(cmd, sizeof(cmd),
             "curl -fsSL --max-time 4 'https://lrclib.net/api/get?track_name=%.900s&artist_name=%.900s' 2>/dev/null",
             t_enc, a_enc);
    if (run_cmd(cmd, resp, sizeof(resp)) != 0 || !resp[0]) {
        snprintf(cmd, sizeof(cmd),
                 "curl -fsSL --max-time 4 'https://lrclib.net/api/search?q=%.900s+%.900s' 2>/dev/null",
                 t_enc, a_enc);
        if (run_cmd(cmd, resp, sizeof(resp)) != 0 || !resp[0]) {
            return 0;
        }
    }
    return parse_lrclib_response(resp, lines, max_lines, has_timestamps);
}

#define MAX_KRC_WORDS 4096
#define MAX_ALIGN_WORDS 1600
#define MATCH_BUF_LEN 96

typedef struct {
    double start_sec;
    char norm[MATCH_BUF_LEN];
} krc_word_t;

typedef struct {
    char norm[MATCH_BUF_LEN];
} align_word_t;

static void norm_match_text(const char *src, char *out, size_t out_len) {
    if (out_len == 0) return;
    size_t j = 0;
    if (src) {
        for (const unsigned char *p = (const unsigned char *)src; *p && j + 1 < out_len; p++) {
            unsigned char c = *p;
            if (c >= 'A' && c <= 'Z') out[j++] = (char)(c - 'A' + 'a');
            else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80) {
                out[j++] = (char)c;
            }
        }
    }
    out[j] = '\0';
}

static int word_edit_distance_cap(const char *a, const char *b, int maxd) {
    int la = (int)strlen(a);
    int lb = (int)strlen(b);
    if (abs(la - lb) > maxd) return maxd + 1;
    if (la == 0) return lb;
    if (lb == 0) return la;
    if (la >= MATCH_BUF_LEN || lb >= MATCH_BUF_LEN) return maxd + 1;
    int prev[MATCH_BUF_LEN], cur[MATCH_BUF_LEN];
    for (int j = 0; j <= lb; j++) prev[j] = j;
    for (int i = 1; i <= la; i++) {
        cur[0] = i;
        int row_min = cur[0];
        for (int j = 1; j <= lb; j++) {
            int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            int v = prev[j - 1] + cost;
            int up = prev[j] + 1;
            int left = cur[j - 1] + 1;
            if (up < v) v = up;
            if (left < v) v = left;
            cur[j] = v;
            if (v < row_min) row_min = v;
        }
        if (row_min > maxd) return maxd + 1;
        memcpy(prev, cur, (size_t)(lb + 1) * sizeof(int));
    }
    return prev[lb];
}

static float word_similarity(const char *a, const char *b) {
    if (!a[0] || !b[0]) return 0.0f;
    if (strcmp(a, b) == 0) return 1.0f;
    size_t la = strlen(a), lb = strlen(b);
    if (lb >= 5 && la >= lb && strncmp(a, b, lb) == 0 &&
        (float)lb / (float)la >= 0.45f) {
        return 0.78f;
    }
    if (la >= 5 && lb >= la && strncmp(a, b, la) == 0 &&
        (float)la / (float)lb >= 0.45f) {
        return 0.78f;
    }
    if (la >= 4 && lb >= 4) {
        size_t mn = la < lb ? la : lb;
        size_t mx = la > lb ? la : lb;
        if ((float)mn / (float)mx >= 0.45f &&
            (strstr(a, b) != NULL || strstr(b, a) != NULL)) {
            return 0.70f;
        }
    }
    if (la < 3 || lb < 3) return 0.0f;
    if ((int)la - (int)lb > 2 || (int)lb - (int)la > 2) return 0.0f;
    int d = word_edit_distance_cap(a, b, 2);
    if (d > 2) return 0.0f;
    float s = 1.0f - (float)d / (float)(la > lb ? la : lb);
    return s >= 0.58f ? s : 0.0f;
}

static int phrase_match(const char *a, const char *b) {
    if (!a[0] || !b[0]) return 0;
    if (strcmp(a, b) == 0) return 1;
    size_t la = strlen(a), lb = strlen(b);
    size_t mn = la < lb ? la : lb;
    if (mn >= 4 && (strstr(a, b) != NULL || strstr(b, a) != NULL)) return 1;
    size_t mx = la > lb ? la : lb;
    int maxd = (int)(mx / 5);
    if (maxd < 1) maxd = 1;
    if (maxd > 4) maxd = 4;
    if ((int)(la > lb ? la - lb : lb - la) > maxd) return 0;
    return word_edit_distance_cap(a, b, maxd) <= maxd;
}

static void ensure_line_words(lyric_line_t *ll) {
    if (!ll || ll->word_count > 0 || !ll->text[0]) return;
    const char *p = ll->text;
    while (*p && ll->word_count < MAX_WORDS_PER_LINE) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *start = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        size_t len = (size_t)(p - start);
        if (len >= sizeof(ll->words[0].text)) len = sizeof(ll->words[0].text) - 1;
        lyric_word_t *w = &ll->words[ll->word_count];
        memcpy(w->text, start, len);
        w->text[len] = '\0';
        w->start_sec = ll->time_sec;
        w->space_before = ll->word_count > 0 ? 1 : 0;
        ll->word_count++;
    }
}

static void krc_add_words_from_text(const char *s, const char *end, double ts,
                                    krc_word_t *out, int *count, int max_words) {
    char norm[MATCH_BUF_LEN];
    int nl = 0;
    for (const char *p = s; p < end; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'A' && c <= 'Z') {
            if (nl < MATCH_BUF_LEN - 1) norm[nl++] = (char)(c - 'A' + 'a');
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80) {
            if (nl < MATCH_BUF_LEN - 1) norm[nl++] = (char)c;
        } else if (c == '\'' && nl > 0) {
            continue;
        } else if (nl > 0) {
            norm[nl] = '\0';
            if (*count < max_words) {
                out[*count].start_sec = ts;
                snprintf(out[*count].norm, sizeof(out[*count].norm), "%.95s", norm);
                (*count)++;
            }
            nl = 0;
        }
    }
    if (nl > 0 && *count < max_words) {
        norm[nl] = '\0';
        out[*count].start_sec = ts;
        snprintf(out[*count].norm, sizeof(out[*count].norm), "%.95s", norm);
        (*count)++;
    }
}

static int parse_krc_words(const char *krc, size_t len, krc_word_t *out, int max_words) {
    int count = 0;
    const char *p = krc;
    const char *buf_end = krc + len;
    while (p < buf_end) {
        const char *nl = memchr(p, '\n', (size_t)(buf_end - p));
        const char *line_end = nl ? nl : buf_end;
        if (line_end > p && line_end[-1] == '\r') line_end--;

        if (line_end - p > 4 && p[0] == '[') {
            const char *q = p + 1;
            long long start_ms = 0;
            int digits = 0;
            while (q < line_end && *q >= '0' && *q <= '9') {
                start_ms = start_ms * 10 + (*q - '0');
                q++;
                digits++;
            }
            if (digits > 0 && q < line_end && *q == ',') {
                q++;
                while (q < line_end && *q >= '0' && *q <= '9') q++;
                if (q < line_end && *q == ']') {
                    q++;
                    while (q < line_end) {
                        const char *lt = memchr(q, '<', (size_t)(line_end - q));
                        if (!lt) break;
                        q = lt + 1;
                        long long off_ms = 0;
                        int od = 0;
                        while (q < line_end && *q >= '0' && *q <= '9') {
                            off_ms = off_ms * 10 + (*q - '0');
                            q++;
                            od++;
                        }
                        if (od == 0) continue;
                        const char *gt = memchr(q, '>', (size_t)(line_end - q));
                        if (!gt) break;
                        const char *text_start = gt + 1;
                        const char *next = memchr(text_start, '<', (size_t)(line_end - text_start));
                        if (!next) next = line_end;
                        double ts = ((double)start_ms + (double)off_ms) / 1000.0;
                        krc_add_words_from_text(text_start, next, ts, out, &count, max_words);
                        q = next;
                    }
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return count;
}

static void krc_line_add_token(lyric_line_t *ll, const char *s, const char *end, double ts) {
    size_t tlen = strlen(ll->text);
    const char *p = s;
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (isspace(c)) {
            if (tlen > 0 && ll->text[tlen - 1] != ' ' && tlen + 1 < MAX_LYRIC_LEN) {
                ll->text[tlen++] = ' ';
                ll->text[tlen] = '\0';
            }
            p++;
            continue;
        }
        const char *we = p;
        while (we < end && !isspace((unsigned char)*we)) we++;
        if (ll->word_count < MAX_WORDS_PER_LINE) {
            lyric_word_t *w = &ll->words[ll->word_count];
            size_t wl = (size_t)(we - p);
            if (wl > sizeof(w->text) - 1) wl = sizeof(w->text) - 1;
            memcpy(w->text, p, wl);
            w->text[wl] = '\0';
            w->start_sec = ts;
            w->space_before = (ll->word_count > 0);
            ll->word_count++;
            size_t room = MAX_LYRIC_LEN - 1 - tlen;
            size_t copy = (size_t)(we - p);
            if (copy > room) copy = room;
            memcpy(ll->text + tlen, p, copy);
            tlen += copy;
            ll->text[tlen] = '\0';
        }
        p = we;
    }
}

static int krc_line_is_metadata(const lyric_line_t *ll) {
    static const char *markers[] = {
        "作词", "作曲", "编曲", "制作", "出品", "监制", "混音", "母带",
        "吉他", "录音", "和声", "统筹", "发行", "演唱", "原唱", "词：", "曲：",
        "改编", "改唱", "英语版", "翻译",
        "kugou", "酷狗", "歌词", "lyrics", "arranger", "composer", "producer",
        NULL
    };
    char low[MAX_LYRIC_LEN];
    size_t j = 0;
    for (const char *p = ll->text; *p && j + 1 < sizeof(low); p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'A' && c <= 'Z') low[j++] = (char)(c - 'A' + 'a');
        else low[j++] = (char)c;
    }
    low[j] = '\0';
    for (int i = 0; markers[i]; i++) {
        if (strstr(low, markers[i])) return 1;
    }
    if (ll->word_count >= 8) {
        int short_words = 0;
        for (int w = 0; w < ll->word_count; w++) {
            if (strlen(ll->words[w].text) <= 1) short_words++;
        }
        if (short_words * 3 >= ll->word_count * 2) return 1;
    }
    return 0;
}

static int parse_krc_lines(const char *krc, size_t len, lyric_line_t *lines, int max_lines) {
    int count = 0;
    const char *p = krc;
    const char *buf_end = krc + len;
    while (p < buf_end && count < max_lines) {
        const char *nl = memchr(p, '\n', (size_t)(buf_end - p));
        const char *line_end = nl ? nl : buf_end;
        if (line_end > p && line_end[-1] == '\r') line_end--;
        if (line_end - p > 4 && p[0] == '[') {
            const char *q = p + 1;
            long long start_ms = 0;
            int digits = 0;
            while (q < line_end && *q >= '0' && *q <= '9') {
                start_ms = start_ms * 10 + (*q - '0');
                q++;
                digits++;
            }
            long long dur_ms = 0;
            if (digits > 0 && q < line_end && *q == ',') {
                q++;
                while (q < line_end && *q >= '0' && *q <= '9') {
                    dur_ms = dur_ms * 10 + (*q - '0');
                    q++;
                }
                if (q < line_end && *q == ']') {
                    q++;
                    lyric_line_t *ll = &lines[count];
                    memset(ll, 0, sizeof(*ll));
                    ll->time_sec = (double)start_ms / 1000.0;
                    ll->end_sec = (double)(start_ms + dur_ms) / 1000.0;
                    while (q < line_end) {
                        const char *lt = memchr(q, '<', (size_t)(line_end - q));
                        if (!lt) break;
                        q = lt + 1;
                        long long off_ms = 0;
                        int od = 0;
                        while (q < line_end && *q >= '0' && *q <= '9') {
                            off_ms = off_ms * 10 + (*q - '0');
                            q++;
                            od++;
                        }
                        if (od == 0) continue;
                        const char *gt = memchr(q, '>', (size_t)(line_end - q));
                        if (!gt) break;
                        const char *text_start = gt + 1;
                        const char *next = memchr(text_start, '<', (size_t)(line_end - text_start));
                        if (!next) next = line_end;
                        double ts = ((double)start_ms + (double)off_ms) / 1000.0;
                        if (ts < ll->time_sec) ts = ll->time_sec;
                        if (ll->end_sec > ll->time_sec && ts > ll->end_sec) ts = ll->end_sec;
                        krc_line_add_token(ll, text_start, next, ts);
                        q = next;
                    }
                    size_t tlen = strlen(ll->text);
                    while (tlen > 0 && ll->text[tlen - 1] == ' ') ll->text[--tlen] = '\0';
                    double prev = -1.0;
                    for (int w = 0; w < ll->word_count; w++) {
                        if (ll->words[w].start_sec < prev) ll->words[w].start_sec = prev;
                        prev = ll->words[w].start_sec;
                    }
                    if (ll->text[0] && !krc_line_is_metadata(ll)) count++;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return count;
}

static int base64_decode(const char *in, unsigned char *out, size_t out_cap, size_t *out_len) {
    uint32_t buf = 0;
    int bits = 0;
    size_t o = 0;
    for (const char *p = in; *p; p++) {
        unsigned char c = (unsigned char)*p;
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') break;
        else continue;
        buf = (buf << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= out_cap) return -1;
            out[o++] = (unsigned char)((buf >> bits) & 0xFF);
            if (bits == 0) buf = 0;
            else buf &= (1u << bits) - 1u;
        }
    }
    *out_len = o;
    return 0;
}

static const char *find_json_obj_end(const char *start) {
    int depth = 0;
    int in_str = 0;
    int esc = 0;
    for (const char *p = start; *p; p++) {
        char c = *p;
        if (in_str) {
            if (esc) esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"') in_str = 0;
            continue;
        }
        if (c == '"') {
            in_str = 1;
        } else if (c == '{') {
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0) return p;
        }
    }
    return NULL;
}

static int extract_json_number(const char *json, const char *key, long long *out) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%.120s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p < '0' || *p > '9') return 0;
    long long v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        p++;
    }
    *out = v;
    return 1;
}

static int fetch_kugou_krc(const char *title, const char *artist, double track_len,
                           krc_word_t *out, int max_words,
                           lyric_line_t *out_lines, int max_lines, int *out_line_count) {
    if (out_line_count) *out_line_count = 0;
    if (!title || !title[0]) return 0;

    char title_norm[MATCH_BUF_LEN], artist_norm[MATCH_BUF_LEN];
    norm_match_text(title, title_norm, sizeof(title_norm));
    norm_match_text(artist ? artist : "", artist_norm, sizeof(artist_norm));

    char keyword[512], kw_enc[1024], cmd[4096];
    if (artist && artist[0]) {
        snprintf(keyword, sizeof(keyword), "%.220s - %.220s", artist, title);
    } else {
        snprintf(keyword, sizeof(keyword), "%.220s", title);
    }
    url_encode(keyword, kw_enc, sizeof(kw_enc));
    int dur_ms = (track_len > 0.5) ? (int)(track_len * 1000.0 + 0.5) : 0;

    static char resp[131072];
    snprintf(cmd, sizeof(cmd),
             "curl -fsSL --max-time 5 -A 'Mozilla/5.0 (X11; Linux x86_64) "
             "AppleWebKit/537.36 Chrome/130 Safari/537.36' "
             "'https://krcs.kugou.com/search?ver=1&man=yes&client=mv&keyword=%.900s&duration=%d' "
             "2>/dev/null",
             kw_enc, dur_ms);
    if (run_cmd(cmd, resp, sizeof(resp)) != 0 || !resp[0]) return 0;

    const char *cand = strstr(resp, "\"candidates\"");
    if (!cand) return 0;
    const char *p = strchr(cand, '[');
    if (!p) return 0;
    p++;

    int attempts = 0;
    static char download_resp[262144];
    static char content[262144];
    static unsigned char decoded[262144];
    static char krc_text[524288];
    static const unsigned char krc_key[16] = {
        0x40, 0x47, 0x61, 0x77, 0x5e, 0x32, 0x74, 0x47,
        0x51, 0x36, 0x31, 0x2d, 0xce, 0xd2, 0x6e, 0x69
    };

    while (*p && *p != ']' && attempts < 8) {
        const char *ob = strchr(p, '{');
        if (!ob) break;
        const char *rb = strchr(p, ']');
        if (rb && rb < ob) break;
        const char *oe = find_json_obj_end(ob);
        if (!oe) break;
        char obj[8192];
        size_t olen = (size_t)(oe - ob + 1);
        if (olen >= sizeof(obj)) olen = sizeof(obj) - 1;
        memcpy(obj, ob, olen);
        obj[olen] = '\0';
        p = oe + 1;

        char id[128] = {0}, accesskey[256] = {0}, singer[256] = {0}, song[256] = {0};
        if (!extract_json_field(obj, "id", id, sizeof(id)) || !id[0]) continue;
        if (!extract_json_field(obj, "accesskey", accesskey, sizeof(accesskey)) || !accesskey[0]) continue;
        extract_json_field(obj, "singer", singer, sizeof(singer));
        extract_json_field(obj, "song", song, sizeof(song));

        char song_norm[MATCH_BUF_LEN], singer_norm[MATCH_BUF_LEN];
        norm_match_text(song, song_norm, sizeof(song_norm));
        norm_match_text(singer, singer_norm, sizeof(singer_norm));
        if (!phrase_match(title_norm, song_norm)) continue;
        if (artist_norm[0] && !phrase_match(artist_norm, singer_norm)) continue;

        long long cand_dur = 0;
        if (track_len > 1.0 && extract_json_number(obj, "duration", &cand_dur) &&
            cand_dur > 0 && fabs((double)cand_dur / 1000.0 - track_len) > 10.0) {
            continue;
        }

        attempts++;
        char id_enc[256], key_enc[512];
        url_encode(id, id_enc, sizeof(id_enc));
        url_encode(accesskey, key_enc, sizeof(key_enc));
        snprintf(cmd, sizeof(cmd),
                 "curl -fsSL --max-time 5 -A 'Mozilla/5.0 (X11; Linux x86_64) "
                 "AppleWebKit/537.36 Chrome/130 Safari/537.36' "
                 "'https://lyrics.kugou.com/download?ver=1&client=pc&id=%.200s"
                 "&accesskey=%.400s&fmt=krc&charset=utf8' 2>/dev/null",
                 id_enc, key_enc);
        if (run_cmd(cmd, download_resp, sizeof(download_resp)) != 0 || !download_resp[0]) continue;
        if (!extract_json_field(download_resp, "content", content, sizeof(content)) || !content[0]) continue;

        size_t dlen = 0;
        if (base64_decode(content, decoded, sizeof(decoded), &dlen) != 0) continue;
        if (dlen < 8 || memcmp(decoded, "krc1", 4) != 0) continue;
        for (size_t i = 4; i < dlen; i++) {
            decoded[i] ^= krc_key[(i - 4) % 16];
        }
        uLongf klen = (uLongf)(sizeof(krc_text) - 1);
        if (uncompress((Bytef *)krc_text, &klen, decoded + 4, (uLong)(dlen - 4)) != Z_OK) continue;
        krc_text[klen] = '\0';
        int n = parse_krc_words(krc_text, (size_t)klen, out, max_words);
        int nlines = 0;
        if (out_lines && out_line_count && max_lines > 0) {
            nlines = parse_krc_lines(krc_text, (size_t)klen, out_lines, max_lines);
        }
        if (n > 0 || nlines > 0) {
            if (out_line_count) *out_line_count = nlines;
            return n;
        }
    }
    return 0;
}

static int apply_krc_word_timings(lyric_line_t *lines, int count,
                                  const krc_word_t *kwords, int nkw) {
    if (count <= 0 || nkw <= 0) return 0;

    int *line_offsets = calloc((size_t)count + 1, sizeof(int));
    if (!line_offsets) return 0;

    align_word_t *targets = calloc(MAX_ALIGN_WORDS, sizeof(align_word_t));
    if (!targets) {
        free(line_offsets);
        return 0;
    }

    int ntw = 0;
    for (int i = 0; i < count; i++) {
        line_offsets[i] = ntw;
        ensure_line_words(&lines[i]);
        for (int w = 0; w < lines[i].word_count; w++) {
            if (ntw >= MAX_ALIGN_WORDS) break;
            norm_match_text(lines[i].words[w].text, targets[ntw].norm, MATCH_BUF_LEN);
            ntw++;
        }
        if (ntw >= MAX_ALIGN_WORDS) break;
    }
    line_offsets[count] = ntw;
    if (ntw < 2) {
        free(line_offsets);
        free(targets);
        return 0;
    }

    float *prev = malloc(((size_t)nkw + 1) * sizeof(float));
    float *cur = malloc(((size_t)nkw + 1) * sizeof(float));
    unsigned char *trace = malloc((size_t)ntw * ((size_t)nkw + 1));
    int *map = malloc((size_t)ntw * sizeof(int));
    if (!prev || !cur || !trace || !map) {
        free(line_offsets);
        free(targets);
        free(prev);
        free(cur);
        free(trace);
        free(map);
        return 0;
    }
    for (int j = 0; j <= nkw; j++) prev[j] = -(float)j * 0.9f;
    for (int i = 1; i <= ntw; i++) {
        cur[0] = -(float)i * 0.9f;
        const char *tn = targets[i - 1].norm;
        for (int j = 1; j <= nkw; j++) {
            float best = -1000000000.0f;
            unsigned char dir = 0;
            float sim = tn[0] ? word_similarity(tn, kwords[j - 1].norm) : 0.0f;
            if (sim > 0.0f) best = prev[j - 1] + sim * 4.0f;
            float up = prev[j] - 0.9f;
            if (up > best) {
                best = up;
                dir = 1;
            }
            float left = cur[j - 1] - 0.9f;
            if (left > best) {
                best = left;
                dir = 2;
            }
            cur[j] = best;
            trace[(size_t)(i - 1) * ((size_t)nkw + 1) + (size_t)j] = dir;
        }
        float *tmp = prev;
        prev = cur;
        cur = tmp;
    }
    for (int i = 0; i < ntw; i++) map[i] = -1;
    int ti = ntw, kj = nkw;
    while (ti > 0 && kj > 0) {
        unsigned char dir = trace[(size_t)(ti - 1) * ((size_t)nkw + 1) + (size_t)kj];
        if (dir == 0) {
            map[ti - 1] = kj - 1;
            ti--;
            kj--;
        } else if (dir == 1) {
            ti--;
        } else {
            kj--;
        }
    }

    double *times = calloc((size_t)count * MAX_WORDS_PER_LINE, sizeof(double));
    unsigned char *line_ok = calloc((size_t)count, 1);
    if (!times || !line_ok) {
        free(line_offsets);
        free(targets);
        free(prev);
        free(cur);
        free(trace);
        free(map);
        free(times);
        free(line_ok);
        return 0;
    }

    int valid_lines = 0;
    for (int i = 0; i < count; i++) {
        int wc = lines[i].word_count;
        if (wc < 2 || wc > MAX_WORDS_PER_LINE) continue;
        double t[MAX_WORDS_PER_LINE];
        int matched = 0;
        for (int w = 0; w < wc; w++) {
            int mi = (line_offsets[i] + w < ntw) ? map[line_offsets[i] + w] : -1;
            if (mi >= 0) {
                t[w] = kwords[mi].start_sec;
                matched++;
            } else {
                t[w] = NAN;
            }
        }
        if (matched == 0 || matched * 2 < wc) continue;

        for (int w = 0; w < wc; w++) {
            if (!isnan(t[w])) continue;
            int p = w - 1;
            while (p >= 0 && isnan(t[p])) p--;
            int q = w + 1;
            while (q < wc && isnan(t[q])) q++;
            if (p >= 0 && q < wc) {
                t[w] = t[p] + (t[q] - t[p]) * ((double)(w - p) / (double)(q - p));
            } else if (p >= 0) {
                t[w] = t[p] + 0.25 * (double)(w - p);
                if (lines[i].end_sec > lines[i].time_sec && t[w] > lines[i].end_sec) {
                    t[w] = lines[i].end_sec;
                }
            } else {
                t[w] = t[q] - 0.25 * (double)(q - w);
                if (lines[i].time_sec >= 0.0 && t[w] < lines[i].time_sec) {
                    t[w] = lines[i].time_sec;
                }
            }
        }

        int valid = 1;
        for (int w = 0; w < wc; w++) {
            if (w > 0) {
                if (t[w] < t[w - 1] - 0.05) {
                    valid = 0;
                    break;
                }
                if (t[w] < t[w - 1]) t[w] = t[w - 1];
            }
            if (t[w] < lines[i].time_sec - 0.85 || t[w] > lines[i].end_sec + 0.85) {
                valid = 0;
                break;
            }
        }
        if (!valid || t[wc - 1] - t[0] < 0.005) continue;

        for (int w = 0; w < wc; w++) {
            times[(size_t)i * MAX_WORDS_PER_LINE + (size_t)w] = t[w];
        }
        line_ok[i] = 1;
        valid_lines++;
    }

    if (valid_lines > 0 && valid_lines * 4 >= count) {
        for (int i = 0; i < count; i++) {
            if (!line_ok[i]) continue;
            for (int w = 0; w < lines[i].word_count; w++) {
                lines[i].words[w].start_sec = times[(size_t)i * MAX_WORDS_PER_LINE + (size_t)w];
            }
        }
    } else {
        valid_lines = 0;
    }

    free(line_offsets);
    free(targets);
    free(prev);
    free(cur);
    free(trace);
    free(map);
    free(times);
    free(line_ok);
    return valid_lines;
}

static void prepare_line_ends(lyric_line_t *lines, int count, double track_len) {
    for (int i = 0; i < count; i++) {
        lyric_line_t *ll = &lines[i];
        double start = ll->time_sec;
        if (start < 0.0) continue;
        double next_time = -1.0;
        if (i + 1 < count && lines[i + 1].time_sec > start) {
            next_time = lines[i + 1].time_sec;
        }
        double end = ll->end_sec;
        if (next_time > start && (end <= start || next_time < end)) {
            end = next_time;
        }
        if (end <= start) {
            if (track_len > start) {
                end = track_len;
                if (end - start > 8.0) end = start + 8.0;
            } else {
                end = start + 4.0;
            }
        }
        ll->end_sec = end;
    }
}

static int fetch_lyrics(const char *title, const char *artist,
                        lyric_line_t *lines, int max_lines,
                        int *has_timestamps, double track_len) {
    *has_timestamps = 0;
    if (!title || !title[0] || strcmp(title, "nothing playing") == 0) {
        return 0;
    }

    lyric_line_t *red = calloc((size_t)max_lines, sizeof(lyric_line_t));
    if (!red) return 0;
    int n_red = try_fetch_lrc_red(title, artist, red, max_lines, has_timestamps, track_len);
    int red_has_ts = *has_timestamps;
    if (n_red > 0) prepare_line_ends(red, n_red, track_len);
    if (n_red > 0 && lyrics_have_word_timing(red, n_red)) {
        memcpy(lines, red, (size_t)n_red * sizeof(lyric_line_t));
        free(red);
        return n_red;
    }

    int red_ok = n_red > 0 && red_has_ts;
    krc_word_t *kwords = malloc(MAX_KRC_WORDS * sizeof(krc_word_t));
    lyric_line_t *kg = calloc((size_t)max_lines, sizeof(lyric_line_t));
    int nkw = 0;
    int n_kg = 0;
    if (kwords && kg) {
        nkw = fetch_kugou_krc(title, artist, track_len, kwords, MAX_KRC_WORDS,
                              kg, max_lines, &n_kg);
    }
    if (nkw > 0 && red_ok) {
        memcpy(lines, red, (size_t)n_red * sizeof(lyric_line_t));
        *has_timestamps = red_has_ts;
        if (apply_krc_word_timings(lines, n_red, kwords, nkw) > 0 &&
            lyrics_have_word_timing(lines, n_red)) {
            free(kwords);
            free(kg);
            free(red);
            return n_red;
        }
    } else if (nkw > 0 && n_kg > 0) {
        memcpy(lines, kg, (size_t)n_kg * sizeof(lyric_line_t));
        *has_timestamps = 1;
        prepare_line_ends(lines, n_kg, track_len);
        free(kwords);
        free(kg);
        free(red);
        return n_kg;
    }

    lyric_line_t *lr = calloc((size_t)max_lines, sizeof(lyric_line_t));
    int n_lr = 0;
    int lr_has_ts = 0;
    if (lr) {
        n_lr = fetch_lrclib_lyrics(title, artist, lr, max_lines, &lr_has_ts);
    }
    if (n_lr > 0 && lyrics_have_word_timing(lr, n_lr)) {
        memcpy(lines, lr, (size_t)n_lr * sizeof(lyric_line_t));
        *has_timestamps = lr_has_ts;
        prepare_line_ends(lines, n_lr, track_len);
        free(kwords);
        free(kg);
        free(lr);
        free(red);
        return n_lr;
    }

    int n = 0;
    if (n_red > 0) {
        memcpy(lines, red, (size_t)n_red * sizeof(lyric_line_t));
        *has_timestamps = red_has_ts;
        n = n_red;
    } else if (n_lr > 0) {
        memcpy(lines, lr, (size_t)n_lr * sizeof(lyric_line_t));
        *has_timestamps = lr_has_ts;
        prepare_line_ends(lines, n_lr, track_len);
        n = n_lr;
    } else if (n_kg > 0) {
        memcpy(lines, kg, (size_t)n_kg * sizeof(lyric_line_t));
        *has_timestamps = 1;
        prepare_line_ends(lines, n_kg, track_len);
        n = n_kg;
    }
    free(kwords);
    free(kg);
    free(lr);
    free(red);
    return n;
}

typedef struct {
    pthread_mutex_t mu;
    pthread_t tid;
    int done;
    int count;
    int has_timestamps;
    char track_key[512];
    char title[256];
    char artist[256];
    double len_sec;
    lyric_line_t lines[MAX_LYRIC_LINES];
} lyrics_job_t;

static void *lyrics_fetch_thread(void *arg) {
    lyrics_job_t *job = (lyrics_job_t *)arg;
    int count = fetch_lyrics(job->title, job->artist, job->lines, MAX_LYRIC_LINES,
                             &job->has_timestamps, job->len_sec);
    pthread_mutex_lock(&job->mu);
    job->count = count;
    job->done = 1;
    pthread_mutex_unlock(&job->mu);
    return NULL;
}

static lyrics_job_t *lyrics_job_start(const char *title, const char *artist,
                                      double len_sec, const char *track_key) {
    lyrics_job_t *job = calloc(1, sizeof(*job));
    if (!job) return NULL;
    if (pthread_mutex_init(&job->mu, NULL) != 0) {
        free(job);
        return NULL;
    }
    snprintf(job->title, sizeof(job->title), "%.250s", title ? title : "");
    snprintf(job->artist, sizeof(job->artist), "%.250s", artist ? artist : "");
    snprintf(job->track_key, sizeof(job->track_key), "%.500s", track_key ? track_key : "");
    job->len_sec = len_sec;
    if (pthread_create(&job->tid, NULL, lyrics_fetch_thread, job) != 0) {
        pthread_mutex_destroy(&job->mu);
        free(job);
        return NULL;
    }
    return job;
}

static int utf8_is_cont(unsigned char c) {
    return (c & 0xC0) == 0x80;
}

static size_t utf8_next_cp(const char *s, size_t n, size_t i) {
    if (i >= n) return n;
    i++;
    while (i < n && utf8_is_cont((unsigned char)s[i])) i++;
    return i;
}

static int utf8_count_cp(const char *s, size_t n) {
    int count = 0;
    for (size_t i = 0; i < n; i++) {
        if (!utf8_is_cont((unsigned char)s[i])) count++;
    }
    return count;
}

static size_t utf8_offset_for_cp(const char *s, size_t n, int cps) {
    if (cps <= 0) return 0;
    size_t i = 0;
    int seen = 0;
    while (i < n && seen < cps) {
        i++;
        while (i < n && utf8_is_cont((unsigned char)s[i])) i++;
        seen++;
    }
    return i;
}

#define MAX_LYRIC_SEGS 8192

typedef struct {
    int line;
    size_t start;
    size_t end;
} lyric_seg_t;

static int append_line_segments(const lyric_line_t *ll, int line_index, int width,
                                lyric_seg_t *out, int count, int max) {
    if (!ll || width < 1) return count;
    size_t n = strlen(ll->text);
    size_t pos = 0;
    while (pos < n && count < max) {
        size_t start = pos;
        size_t i = pos;
        size_t last_space = 0;
        int have_space = 0;
        int cps = 0;
        while (i < n && cps < width) {
            size_t cp = i;
            i = utf8_next_cp(ll->text, n, i);
            cps++;
            if (ll->text[cp] == ' ' || ll->text[cp] == '\t') {
                last_space = cp;
                have_space = 1;
            }
        }
        size_t end = i;
        if (i < n) {
            if (have_space && last_space > start) {
                end = last_space;
                pos = last_space + 1;
            } else {
                pos = i;
            }
        } else {
            pos = n;
        }
        while (end > start && (ll->text[end - 1] == ' ' || ll->text[end - 1] == '\t')) end--;
        if (end > start) {
            out[count].line = line_index;
            out[count].start = start;
            out[count].end = end;
            count++;
        }
        if (pos <= start) break;
    }
    return count;
}

static void word_text_spans(const lyric_line_t *ll, size_t *ws, size_t *we) {
    size_t n = strlen(ll->text);
    size_t cursor = 0;
    for (int w = 0; w < ll->word_count; w++) {
        const char *wt = ll->words[w].text;
        size_t wl = strlen(wt);
        const char *found = (wl > 0 && cursor <= n) ? strstr(ll->text + cursor, wt) : NULL;
        if (found) {
            size_t off = (size_t)(found - ll->text);
            ws[w] = off;
            we[w] = off + wl;
            cursor = off + wl;
        } else {
            ws[w] = cursor;
            we[w] = cursor + wl;
            if (we[w] > n) we[w] = n;
            cursor = we[w];
        }
    }
}

static int word_style_at(const lyric_line_t *ll, int cur_w, double pos_sec,
                         const size_t *ws, const size_t *we, size_t pos) {
    int w = -1;
    for (int k = 0; k < ll->word_count; k++) {
        if (pos >= ws[k] && pos < we[k]) {
            w = k;
            break;
        }
    }
    if (w < 0) {
        for (int k = 0; k < ll->word_count; k++) {
            if (we[k] <= pos) w = k;
            else break;
        }
        if (w < 0) w = 0;
    }
    if (w == cur_w) return 2;
    if (ll->words[w].start_sec >= 0.0 && ll->words[w].start_sec <= pos_sec) return 1;
    return 0;
}

static void render_lyric_segment(const lyric_line_t *ll, int active_line,
                                 double pos_sec, int col, int row, int width,
                                 size_t seg_start, size_t seg_end) {
    printf("\x1b[%d;%dH%*s", row, col, width, "");
    if (!ll || width <= 0) return;
    size_t n = strlen(ll->text);
    if (seg_start > n) seg_start = n;
    if (seg_end > n) seg_end = n;
    if (seg_end <= seg_start) return;
    const char *text = ll->text;

    if (!active_line) {
        printf("\x1b[%d;%dH\x1b[2m%.*s\x1b[0m", row, col,
               (int)(seg_end - seg_start), text + seg_start);
        return;
    }

    if (ll->word_count > 1 && has_distinct_word_times(ll)) {
        size_t ws[MAX_WORDS_PER_LINE], we[MAX_WORDS_PER_LINE];
        word_text_spans(ll, ws, we);
        int cur_w = -1;
        for (int w = 0; w < ll->word_count; w++) {
            if (ll->words[w].start_sec >= 0.0 && ll->words[w].start_sec <= pos_sec) {
                cur_w = w;
            }
        }
        printf("\x1b[%d;%dH", row, col);
        int cur_style = -1;
        for (size_t i = seg_start; i < seg_end; ) {
            size_t j = utf8_next_cp(text, seg_end, i);
            int st = word_style_at(ll, cur_w, pos_sec, ws, we, i);
            if (st != cur_style) {
                fputs(st == 2 ? "\x1b[1;4m" : st == 1 ? "\x1b[1m" : "\x1b[2m", stdout);
                cur_style = st;
            }
            fwrite(text + i, 1, j - i, stdout);
            i = j;
        }
        if (cur_style >= 0) fputs("\x1b[0m", stdout);
    } else if (ll->time_sec >= 0.0 && ll->end_sec > ll->time_sec) {
        double frac = (pos_sec - ll->time_sec) / (ll->end_sec - ll->time_sec);
        if (frac < 0.0) frac = 0.0;
        if (frac > 1.0) frac = 1.0;
        int total_cp = utf8_count_cp(text, n);
        int cut_cp = (int)(frac * (double)total_cp);
        size_t cut = utf8_offset_for_cp(text, n, cut_cp);
        size_t bold_end = cut < seg_start ? seg_start : (cut > seg_end ? seg_end : cut);
        printf("\x1b[%d;%dH", row, col);
        if (bold_end > seg_start) {
            printf("\x1b[1m%.*s\x1b[0m", (int)(bold_end - seg_start), text + seg_start);
        }
        if (seg_end > bold_end) {
            printf("\x1b[2m%.*s\x1b[0m", (int)(seg_end - bold_end), text + bold_end);
        }
    } else {
        printf("\x1b[%d;%dH\x1b[1m%.*s\x1b[0m", row, col,
               (int)(seg_end - seg_start), text + seg_start);
    }
}

static pid_t spawn_cava(int *out_fd, int bars) {
    char cfg_path[] = "/tmp/ktui_cava_XXXXXX";
    int cfg_fd = mkstemp(cfg_path);
    if (cfg_fd < 0) return -1;

    dprintf(cfg_fd,
            "[general]\n"
            "framerate = 30\n"
            "bars = %d\n"
            "monstercat = 1\n"
            "[smoothing]\n"
            "gravity = 120\n"
            "integral = 70\n"
            "[output]\n"
            "method = raw\n"
            "raw_target = /dev/stdout\n"
            "data_format = ascii\n"
            "ascii_max_range = 8\n"
            "bar_delimiter = 59\n",
            bars);
    close(cfg_fd);

    int pipefd[2];
    if (pipe(pipefd) < 0) {
        unlink(cfg_path);
        return -1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(pipefd[1]);
        execlp("cava", "cava", "-p", cfg_path, (char *)NULL);
        _exit(127);
    }

    close(pipefd[1]);
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    *out_fd = pipefd[0];
    return pid;
}

static void fmt_time(double sec, char *buf, size_t len) {
    if (sec < 0) sec = 0;
    int s = (int)sec;
    snprintf(buf, len, "%02d:%02d", s / 60, s % 60);
}

static double monotonic_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static void print_help_and_menu(app_cfg_t *cfg) {
    printf("playtui [-h] [-p sixel|icat|kitty|auto]\n\n");
    printf("image protocols:\n");
    printf("  1) sixel\n");
    printf("  2) icat\n");
    printf("  3) kitty\n");
    printf("  4) auto\n\n");
    printf("select protocol [1-4] or press enter to keep (%s): ", cfg->protocol);
    fflush(stdout);

    char choice[32];
    if (fgets(choice, sizeof(choice), stdin)) {
        trim_ws(choice);
        int changed = 0;
        if (strcmp(choice, "1") == 0 || strcmp(choice, "sixel") == 0) {
            snprintf(cfg->protocol, sizeof(cfg->protocol), "sixel");
            changed = 1;
        } else if (strcmp(choice, "2") == 0 || strcmp(choice, "icat") == 0) {
            snprintf(cfg->protocol, sizeof(cfg->protocol), "icat");
            changed = 1;
        } else if (strcmp(choice, "3") == 0 || strcmp(choice, "kitty") == 0) {
            snprintf(cfg->protocol, sizeof(cfg->protocol), "kitty");
            changed = 1;
        } else if (strcmp(choice, "4") == 0 || strcmp(choice, "auto") == 0) {
            snprintf(cfg->protocol, sizeof(cfg->protocol), "auto");
            changed = 1;
        }
        if (changed) {
            save_config(cfg);
        }
    }
}

int main(int argc, char **argv) {
    app_cfg_t cfg;
    load_config(&cfg);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_help_and_menu(&cfg);
            return 0;
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            snprintf(cfg.protocol, sizeof(cfg.protocol), "%.30s", argv[++i]);
            cfg.has_protocol_arg = 1;
        } else if (strncmp(argv[i], "-p=", 3) == 0) {
            snprintf(cfg.protocol, sizeof(cfg.protocol), "%.30s", argv[i] + 3);
            cfg.has_protocol_arg = 1;
        }
    }

    if (!cfg.has_protocol_arg) {
        save_config(&cfg);
    }

    struct sigaction sa = {0};
    sa.sa_handler = handle_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGWINCH, &sa, NULL);

    init_term();

    char last_url[1024] = {0};
    char last_track_key[512] = {0};
    char *art_buf = NULL;
    int art_dirty = 1;

    lyric_line_t lyric_lines[MAX_LYRIC_LINES];
    int lyric_count = 0;
    int has_timestamps = 0;
    int lyrics_dirty = 1;
    lyrics_job_t *lyrics_job = NULL;

    int bars[MAX_BARS] = {0};
    int num_bars = 64;
    int cava_fd = -1;
    pid_t cava_pid = -1;

    int term_cols = 80, term_rows = 24;

    char status[64] = "Stopped";
    char title[256] = "nothing playing";
    char artist[256] = "";
    double pos_sec = 0.0;
    double len_sec = 0.0;
    double pos_anchor_sec = 0.0;
    double pos_anchor_at = 0.0;
    double last_raw_pos = -1.0;
    double next_poll_at = 0.0;
    int is_playing = 0;

    while (running) {
        if (resized) {
            struct winsize ws;
            if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
                term_cols = ws.ws_col;
                term_rows = ws.ws_row;
            }

            int left_cols = cfg.show_lyrics ? (term_cols * 2) / 3 : term_cols;
            if (left_cols < 20) left_cols = term_cols;

            int target_bars = (left_cols - 12) / 2;
            if (target_bars < 16) target_bars = 16;
            if (target_bars > MAX_BARS) target_bars = MAX_BARS;

            if (target_bars != num_bars || cava_pid < 0) {
                if (cava_pid > 0) {
                    kill(cava_pid, SIGTERM);
                    waitpid(cava_pid, NULL, 0);
                }
                if (cava_fd >= 0) close(cava_fd);
                num_bars = target_bars;
                memset(bars, 0, sizeof(bars));
                cava_pid = spawn_cava(&cava_fd, num_bars);
            }

            printf("\x1b_Ga=d,d=a\x1b\\\x1b[2J");
            art_dirty = 1;
            resized = 0;
        }

        double loop_now = monotonic_sec();
        if (loop_now >= next_poll_at) {
            next_poll_at = loop_now + 0.20;
            char url[1024] = {0};
            char meta[1024] = {0};
            char pos_str[64] = {0};
            double raw_pos = -1.0;
            double t_sample = loop_now;
            int got_status = 0;
            int was_playing_poll = is_playing;

            if (run_cmd("playerctl status 2>/dev/null", status, sizeof(status)) != 0 || !status[0]) {
                strcpy(status, "Stopped");
                strcpy(title, "nothing playing");
                artist[0] = '\0';
                pos_sec = 0;
                len_sec = 0;
                is_playing = 0;
                pos_anchor_sec = 0;
                pos_anchor_at = loop_now;
                last_raw_pos = -1.0;
            } else {
                got_status = 1;
                is_playing = (strcmp(status, "Playing") == 0);
                if (run_cmd("playerctl metadata --format '{{title}}\t{{artist}}\t{{mpris:length}}\t{{mpris:artUrl}}' 2>/dev/null",
                            meta, sizeof(meta)) == 0) {
                    char *t = strtok(meta, "\t");
                    char *a = strtok(NULL, "\t");
                    char *l = strtok(NULL, "\t");
                    char *u = strtok(NULL, "\t");
                    snprintf(title, sizeof(title), "%.250s", t ? t : "unknown");
                    snprintf(artist, sizeof(artist), "%.250s", a ? a : "");
                    len_sec = l ? (atof(l) / 1000000.0) : 0.0;
                    snprintf(url, sizeof(url), "%.1000s", u ? u : "");
                }

                double t_pos_start = monotonic_sec();
                if (run_cmd("playerctl position 2>/dev/null", pos_str, sizeof(pos_str)) == 0) {
                    raw_pos = atof(pos_str);
                }
                t_sample = (t_pos_start + monotonic_sec()) * 0.5;
                loop_now = monotonic_sec();
            }

            char track_key[512];
            snprintf(track_key, sizeof(track_key), "%.250s\t%.250s", title, artist);
            int track_changed = (strcmp(track_key, last_track_key) != 0);
            if (track_changed) {
                snprintf(last_track_key, sizeof(last_track_key), "%.500s", track_key);
                lyrics_dirty = 1;
                lyric_count = 0;
                has_timestamps = 0;
            }

            if (got_status && raw_pos >= 0.0) {
                if (!is_playing) {
                    pos_sec = raw_pos;
                    pos_anchor_sec = raw_pos;
                    pos_anchor_at = t_sample;
                    last_raw_pos = raw_pos;
                } else if (track_changed || last_raw_pos < 0.0 || !was_playing_poll) {
                    pos_sec = raw_pos;
                    pos_anchor_sec = raw_pos;
                    pos_anchor_at = t_sample;
                    last_raw_pos = raw_pos;
                } else if (fabs(raw_pos - last_raw_pos) > 0.0005) {
                    double predicted = pos_anchor_sec + (t_sample - pos_anchor_at);
                    double drift = raw_pos - predicted;
                    if (raw_pos < last_raw_pos - 0.01 || fabs(drift) > 0.35) {
                        pos_anchor_sec = raw_pos;
                        pos_anchor_at = t_sample;
                        pos_sec = raw_pos;
                    } else {
                        pos_anchor_sec = predicted + drift * 0.5;
                        pos_anchor_at = t_sample;
                        pos_sec = pos_anchor_sec;
                    }
                    last_raw_pos = raw_pos;
                }
            }

            if (strcmp(url, last_url) != 0) {
                snprintf(last_url, sizeof(last_url), "%.1000s", url);
                art_dirty = 1;
            }
        }

        if (is_playing) {
            double now = monotonic_sec();
            pos_sec = pos_anchor_sec + (now - pos_anchor_at);
            if (pos_sec < 0.0) pos_sec = 0.0;
            if (len_sec > 0.0 && pos_sec > len_sec) pos_sec = len_sec;
        }

        if (lyrics_job) {
            int done = 0;
            int count = 0;
            int job_has_timestamps = 0;
            int same_track = 0;
            pthread_mutex_lock(&lyrics_job->mu);
            done = lyrics_job->done;
            if (done) {
                count = lyrics_job->count;
                job_has_timestamps = lyrics_job->has_timestamps;
                same_track = (strcmp(lyrics_job->track_key, last_track_key) == 0);
            }
            pthread_mutex_unlock(&lyrics_job->mu);
            if (done) {
                pthread_join(lyrics_job->tid, NULL);
                if (same_track && cfg.show_lyrics) {
                    if (count > 0) {
                        memcpy(lyric_lines, lyrics_job->lines, (size_t)count * sizeof(lyric_line_t));
                        lyric_count = count;
                        has_timestamps = job_has_timestamps;
                    } else {
                        lyric_count = 0;
                        has_timestamps = 0;
                    }
                    lyrics_dirty = 0;
                } else if (!same_track) {
                    lyrics_dirty = 1;
                } else {
                    lyrics_dirty = 0;
                }
                pthread_mutex_destroy(&lyrics_job->mu);
                free(lyrics_job);
                lyrics_job = NULL;
            }
        }

        if (cfg.show_lyrics && lyrics_dirty && !lyrics_job) {
            if (title[0] && strcmp(title, "nothing playing") != 0) {
                lyrics_job = lyrics_job_start(title, artist, len_sec, last_track_key);
            } else {
                lyric_count = 0;
                has_timestamps = 0;
            }
            lyrics_dirty = 0;
        }

        int left_cols = cfg.show_lyrics ? (term_cols * 2) / 3 : term_cols;
        if (left_cols < 20) left_cols = term_cols;
        int div_col = cfg.show_lyrics ? left_cols + 1 : -1;
        int lyric_start_col = cfg.show_lyrics ? div_col + 2 : -1;
        int lyric_w = cfg.show_lyrics ? (term_cols - lyric_start_col + 1) : 0;

        int vis_rows = 4;
        int player_lines = 4;
        int avail_for_art = term_rows - vis_rows - player_lines - 3;
        if (avail_for_art < 6) avail_for_art = 6;

        int art_rows = avail_for_art;
        int art_cols = art_rows * 2;
        if (art_cols > left_cols - 6) {
            art_cols = left_cols - 6;
            if (art_cols < 4) art_cols = 4;
            art_rows = art_cols / 2;
            if (art_rows < 3) art_rows = 3;
        }

        if (art_dirty) {
            printf("\x1b_Ga=d,d=a\x1b\\\x1b[2J");
            render_cover(last_url, cfg.protocol, art_cols, art_rows, &art_buf);
            if (art_buf && art_buf[0]) {
                int left_pad = (left_cols - art_cols) / 2;
                if (left_pad < 1) left_pad = 1;
                printf("\x1b[2;%dH%s", left_pad, art_buf);
            }
            art_dirty = 0;
        }

        if (cfg.show_lyrics) {
            for (int r = 1; r <= term_rows; r++) {
                printf("\x1b[%d;%dH│", r, div_col);
            }
            printf("\x1b[2;%dH\x1b[1m%*s\x1b[0m", lyric_start_col, lyric_w > 6 ? 6 : lyric_w, "lyrics");
            int line_idx = 0;
            if (lyric_count > 0) {
                if (has_timestamps) {
                    line_idx = 0;
                    for (int i = 0; i < lyric_count; i++) {
                        if (lyric_lines[i].time_sec >= 0.0 && lyric_lines[i].time_sec <= pos_sec) {
                            line_idx = i;
                        } else if (lyric_lines[i].time_sec > pos_sec) {
                            break;
                        }
                    }
                } else if (len_sec > 0.0) {
                    double p = pos_sec / len_sec;
                    if (p < 0.0) p = 0.0;
                    if (p > 1.0) p = 1.0;
                    line_idx = (int)(p * lyric_count);
                    if (line_idx >= lyric_count) line_idx = lyric_count - 1;
                }
            }
            int avail_l_rows = term_rows - 5;
            if (avail_l_rows < 1) avail_l_rows = 1;

            static lyric_seg_t segs[MAX_LYRIC_SEGS];
            int nsegs = 0;
            for (int i = 0; i < lyric_count && nsegs < MAX_LYRIC_SEGS; i++) {
                nsegs = append_line_segments(&lyric_lines[i], i, lyric_w, segs, nsegs, MAX_LYRIC_SEGS);
            }
            int active_seg = 0;
            for (int i = 0; i < nsegs; i++) {
                if (segs[i].line == line_idx) {
                    active_seg = i;
                    break;
                }
            }
            int start_seg = active_seg - avail_l_rows / 3;
            if (start_seg < 0) start_seg = 0;

            for (int r = 0; r < avail_l_rows; r++) {
                int idx = start_seg + r;
                if (idx < nsegs && lyric_w > 0) {
                    render_lyric_segment(&lyric_lines[segs[idx].line], segs[idx].line == line_idx,
                                         pos_sec, lyric_start_col, 4 + r, lyric_w,
                                         segs[idx].start, segs[idx].end);
                } else if (lyric_w > 0) {
                    printf("\x1b[%d;%dH%*s", 4 + r, lyric_start_col, lyric_w, "");
                }
            }
        }

        if (cava_fd >= 0) {
            char cbuf[2048];
            ssize_t n = read(cava_fd, cbuf, sizeof(cbuf) - 1);
            if (n > 0) {
                cbuf[n] = '\0';
                char *last_line = strrchr(cbuf, '\n');
                if (last_line && last_line > cbuf) {
                    *last_line = '\0';
                    char *prev = strrchr(cbuf, '\n');
                    char *line = prev ? prev + 1 : cbuf;
                    int idx = 0;
                    char *tok = strtok(line, ";");
                    while (tok && idx < num_bars) {
                        bars[idx++] = atoi(tok);
                        tok = strtok(NULL, ";");
                    }
                }
            }
        }

        int ui_row = art_rows + 3;
        if (ui_row < 2) ui_row = 2;
        int pad = 3;
        int inner_w = left_cols - pad * 2;
        if (inner_w < 16) inner_w = 16;

        printf("\x1b[%d;%dH%*s", ui_row, pad, inner_w, "");
        printf("\x1b[%d;%dH\x1b[1m%.*s\x1b[0m", ui_row, pad, inner_w, title);
        printf("\x1b[%d;%dH%*s", ui_row + 1, pad, inner_w, "");
        printf("\x1b[%d;%dH\x1b[2m%.*s\x1b[0m", ui_row + 1, pad, inner_w, artist);

        char p_buf[16], l_buf[16];
        fmt_time(pos_sec, p_buf, sizeof(p_buf));
        fmt_time(len_sec, l_buf, sizeof(l_buf));
        int bar_w = inner_w - 14;
        if (bar_w < 8) bar_w = 8;
        double ratio = (len_sec > 0.0) ? (pos_sec / len_sec) : 0.0;
        if (ratio > 1.0) ratio = 1.0;
        if (ratio < 0.0) ratio = 0.0;
        int filled = (int)(ratio * bar_w);

        printf("\x1b[%d;%dH%*s", ui_row + 2, pad, inner_w, "");
        printf("\x1b[%d;%dH%s ", ui_row + 2, pad, p_buf);
        for (int i = 0; i < bar_w; i++) {
            if (i < filled) fputs("━", stdout);
            else if (i == filled) fputs("●", stdout);
            else fputs("─", stdout);
        }
        printf(" %s", l_buf);

        const char *icon = (strcmp(status, "Playing") == 0) ? "⏸ pause" : "▶ play";
        char ctrl_line[256];
        snprintf(ctrl_line, sizeof(ctrl_line),
                 "[←/→] prev/next   [space] %s   [l] lyrics:%s   [+/-] vol   [q] quit",
                 icon, cfg.show_lyrics ? "on" : "off");
        printf("\x1b[%d;%dH%*s", ui_row + 3, pad, inner_w, "");
        printf("\x1b[%d;%dH%.*s", ui_row + 3, pad, inner_w, ctrl_line);

        int vis_start_row = ui_row + 5;
        int avail_vis = term_rows - vis_start_row;
        if (avail_vis < 1) avail_vis = 1;
        int cur_vis_rows = vis_rows;
        if (cur_vis_rows > avail_vis) cur_vis_rows = avail_vis;

        static const char *blocks[] = {" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
        int vis_span_cols = num_bars * 2 - 1;
        int vis_start_col = (left_cols - vis_span_cols) / 2;
        if (vis_start_col < 1) vis_start_col = 1;

        for (int r = 0; r < cur_vis_rows; r++) {
            printf("\x1b[%d;%dH%*s", vis_start_row + r, 1, left_cols, "");
            printf("\x1b[%d;%dH\x1b[2m", vis_start_row + r, vis_start_col);
            double row_bottom = (double)(cur_vis_rows - 1 - r) * 8.0 / (double)cur_vis_rows;
            double row_top = (double)(cur_vis_rows - r) * 8.0 / (double)cur_vis_rows;
            double span = row_top - row_bottom;
            if (span <= 0.0) span = 1.0;

            for (int b = 0; b < num_bars; b++) {
                double v = (double)bars[b];
                if (v <= row_bottom) {
                    fputs(" ", stdout);
                } else if (v >= row_top) {
                    fputs("█", stdout);
                } else {
                    int idx = (int)(((v - row_bottom) / span) * 8.0 + 0.5);
                    if (idx < 1) idx = 1;
                    if (idx > 8) idx = 8;
                    fputs(blocks[idx], stdout);
                }
                if (b + 1 < num_bars) fputs(" ", stdout);
            }
            fputs("\x1b[0m", stdout);
        }

        fflush(stdout);

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(STDIN_FILENO, &rfds);
        struct timeval tv = {0, 33000};
        if (select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv) > 0) {
            char ch;
            if (read(STDIN_FILENO, &ch, 1) == 1) {
                if (ch == 'q' || ch == 'Q' || ch == 3) {
                    running = 0;
                } else if (ch == ' ') {
                    system("playerctl play-pause >/dev/null 2>&1");
                    next_poll_at = 0.0;
                } else if (ch == 'l') {
                    cfg.show_lyrics = !cfg.show_lyrics;
                    save_config(&cfg);
                    if (cfg.show_lyrics) {
                        lyrics_dirty = 1;
                    }
                    resized = 1;
                } else if (ch == '+' || ch == '=') {
                    system("playerctl volume 0.05+ >/dev/null 2>&1");
                } else if (ch == '-') {
                    system("playerctl volume 0.05- >/dev/null 2>&1");
                } else if (ch == 'r') {
                    resized = 1;
                } else if (ch == '\x1b') {
                    char seq[2];
                    if (read(STDIN_FILENO, &seq[0], 1) == 1 &&
                        read(STDIN_FILENO, &seq[1], 1) == 1 && seq[0] == '[') {
                        if (seq[1] == 'C') {
                            system("playerctl next >/dev/null 2>&1");
                            next_poll_at = 0.0;
                        } else if (seq[1] == 'D') {
                            system("playerctl previous >/dev/null 2>&1");
                            next_poll_at = 0.0;
                        }
                    }
                }
            }
        }
    }

    if (cava_pid > 0) {
        kill(cava_pid, SIGTERM);
        waitpid(cava_pid, NULL, 0);
    }
    if (cava_fd >= 0) close(cava_fd);
    free(art_buf);
    return 0;
}
