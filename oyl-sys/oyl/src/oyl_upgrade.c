/*
 * oyl_upgrade.c — a YAML 1.1 file made YAML 1.2 in place
 *
 * oyl_upgrade reads the stream once, as trees in the source's dialect, and
 * rewrites only what a YAML 1.2 reader would read otherwise: scalars by
 * policy (values keep the source's meaning, keys their text), %YAML 1.1,
 * libyaml's leniencies (\' in double quotes, a block scalar ending the
 * input without a line break, lines not indented past their block) and
 * keys go-yaml v2's merge order overrides. Every other byte stays. Then it
 * reads its output in each reader and in YAML 1.2, and fails rather than
 * hand back a file that reads otherwise than it decided.
 */

#include "oyl_internal.h"
#include "oyl_chars.h"
#include "oyl_simd.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Readers ─────────────────────────────────────────────── */

/* A reader of the file: its schema, and whether it hands programs a
 * timestamp as its text (go-yaml v2) */
typedef struct {
    const oyl_schema *schema;
    bool              ts_text;
    const char       *name;
} reader;

/* A scalar as a reader takes it: its tag and value, unless its tag
 * rejects it. An int beyond 64 bits is its value's canonical text
 * (oyl_schema_big_int), or vague: one too long to compare, never the same
 * as another reading. */
typedef struct {
    bool    ok, vague;
    oyl_key key;
} reading;

typedef struct upgrade upgrade;

/* Do two readings agree: tag and value, -0.0 apart from 0.0 */
static bool same(const reading *a, const reading *b) {
    if (!a->ok || !b->ok) return a->ok == b->ok;
    if (a->vague || b->vague) return false;
    if (oyl_key_cmp(&a->key, &b->key) != 0) return false;
    return a->key.value.kind != OYL_VALUE_FLOAT ||
           signbit(a->key.value.as.f) == signbit(b->key.value.as.f);
}

/* ── State ───────────────────────────────────────────────── */

/* What the upgrade does with a node */
enum {
    N_SAME,      /* nothing: every reader reads it as `expect` */
    N_CHANGED,   /* rewritten: every reader reads it as `expect` */
    N_SKIP,      /* left, its readers disagreeing (reported), or not checked */
    N_REMOVED,   /* commented out */
};

typedef struct {
    uint8_t what;
    bool    told;     /* left and reported */
    size_t  fix;      /* its fix, plus one (0: none) */
    oyl_key expect;
} node_plan;

typedef struct {
    oyl_tree  *tree;
    node_plan *plan;       /* by node */
    bool       left;       /* chooses YAML 1.2: left alone */
} doc;

/* A fix, and the input it replaces */
typedef struct {
    oyl_fix fix;
    size_t  start, end;
} fix_rec;

/* A key of a mapping merged: the mapping, and the key's node (a scalar's
 * or collection's, as oyl_node_entries gives it) */
typedef struct {
    uint32_t map, node;
} mkey;

/* A warning heard while reading */
typedef struct {
    size_t      offset;
    const char *msg;
} heard;

struct upgrade {
    oyl_parser *p;
    oyl_arena  *arena;      /* the parser's: the output and fixes */
    const char *in;
    size_t      len;
    unsigned    flags;
    reader      src[2];     /* the source's readers: one, or both when unknown */
    int         nsrc;
    reader      core;
    const oyl_dialect *check[2];   /* the readers' dialects, to check the output */
    bool        ordered;    /* a reader merges in go-yaml v2's order: fix overrides */
    bool        merge_disagree;    /* readers merge otherwise: report overrides */
    oyl_tree  **go_in;      /* then the input as go-yaml v2 reads it (merges) */
    oyl_arena  *go_arena;
    bool        rereading;  /* the input a second time: warnings already told */
    doc        *docs;
    size_t      ndocs, docs_cap;
    fix_rec    *fixes;
    size_t      nfixes, fixes_cap;
    heard      *heard;
    size_t      nheard, heard_cap;
    size_t      eof_at;     /* the block scalar ending the input without a line break, or SIZE_MAX */
    oyl_warn_fn user_fn;
    void       *user_data;
    size_t     *lines;      /* each line's start */
    size_t      nlines;
    char       *scratch;    /* a spelling being made */
    size_t      slen, scap;
    size_t     *cover;      /* what rewrites and comment-outs replaced: start, end, sorted */
    size_t      ncover;
    oyl_arena  *tmp;        /* for a merge source's entries, reset for each */
    oyl_arena  *big;        /* ints beyond 64 bits, canonical (read_as) */
    /* has_key: the keys of each mapping merged, hashed once per document */
    mkey       *mkeys;
    size_t      mkeys_cap, mkeys_len;
    uint8_t    *mhashed;    /* by node: its keys are in mkeys */
    uint32_t   *mk;         /* a mapping's << that merge (merges()) */
    size_t      mk_cap;
    size_t      nundone;    /* rewrites undone (key_clashes looks again) */
    uint64_t    budget;     /* what the merge checks may still do, in the document */
    bool        limit;      /* past it, or past the tree's: OYL_ERR_LIMIT */
    size_t      limit_at;
    bool        oom;
};

/* read_as, an int beyond 64 bits in arena a (u->big if NULL) */
static reading read_in(upgrade *u, const reader *r, oyl_str text, oyl_scalar_style style, oyl_str tag,
                       oyl_arena *a) {
    reading out = { 0 };
    oyl_value v;
    if (oyl_schema_value_of(r->schema, text, style, tag, &v) != OYL_OK) return out;
    oyl_str t = tag.len ? oyl_key_tag(r->schema, tag, text) : oyl_schema_resolve(r->schema, text, style);
    out.ok = true;
    oyl_key_make(&out.key, t, text, OYL_OK, &v);
    if (r->ts_text && oyl_key_tag_eq(t, OYL_TAG_TIMESTAMP)) {
        out.key.tag = OYL_TAG_STR;
        out.key.value = (oyl_value){ .kind = OYL_VALUE_STR, .as = { .s = text } };
    }
    if (oyl_key_tag_eq(out.key.tag, OYL_TAG_INT) && out.key.value.kind == OYL_VALUE_STR) {
        bool oom = false;
        if (!a && !u->big && !(u->big = oyl_arena_new(4096))) oom = true;
        oyl_str big = oom ? (oyl_str){ NULL, 0 }
                          : oyl_schema_big_int(r->schema, text, style, tag, a ? a : u->big, &oom);
        if (oom) u->oom = true;
        if (big.data) out.key.value.as.s = big;
        else out.vague = true;
    }
    return out;
}

static reading read_as(upgrade *u, const reader *r, oyl_str text, oyl_scalar_style style, oyl_str tag) {
    return read_in(u, r, text, style, tag, NULL);
}

static bool grow(void **arr, size_t *cap, size_t need, size_t size) {
    if (need <= *cap) return true;
    size_t nc = *cap ? *cap * 2 : 16;
    while (nc < need) nc *= 2;
    void *na = realloc(*arr, nc * size);
    if (!na) return false;
    *arr = na;
    *cap = nc;
    return true;
}

static void hear(void *user, oyl_warning code, oyl_mark mark, const char *msg) {
    upgrade *u = user;
    if (code == OYL_WARN_LENIENCY &&
        (msg == oyl_msg_flow_indent || msg == oyl_msg_eof_no_break)) {
        if (grow((void **)&u->heard, &u->heard_cap, u->nheard + 1, sizeof *u->heard))
            u->heard[u->nheard++] = (heard){ mark.offset, msg };
        else
            u->oom = true;
    }
    if (u->user_fn && !u->rereading) u->user_fn(u->user_data, code, mark, msg);
}

/* Text in the parser's arena */
static oyl_str keep(upgrade *u, const char *s, size_t n) {
    char *d = oyl_arena_alloc(u->arena, n + 1, 1);
    if (!d) { u->oom = true; return (oyl_str){ "", 0 }; }
    if (n) memcpy(d, s, n);
    d[n] = '\0';
    return (oyl_str){ d, n };
}

static const char *keepf(upgrade *u, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof buf) n = sizeof buf - 1;
    return keep(u, buf, (size_t)n).data;
}

/* Where offset `at` is: line and column from 1 */
static oyl_mark mark_at(const upgrade *u, size_t at) {
    size_t lo = 0, hi = u->nlines;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (u->lines[mid] <= at) lo = mid; else hi = mid;
    }
    return (oyl_mark){ at, lo + 1, at > u->lines[lo] ? at - u->lines[lo] + 1 : 1 };
}

static fix_rec *add_fix(upgrade *u, oyl_fix_kind kind, size_t start, size_t end, oyl_str after,
                        bool fixed, const char *message) {
    if (!grow((void **)&u->fixes, &u->fixes_cap, u->nfixes + 1, sizeof *u->fixes)) {
        u->oom = true;
        return NULL;
    }
    fix_rec *f = &u->fixes[u->nfixes++];
    f->start = start;
    f->end = end;
    f->fix = (oyl_fix){ .kind = kind, .mark = mark_at(u, start),
                        .before = { u->in + start, end - start },
                        .after = fixed ? after : (oyl_str){ "", 0 },
                        .fixed = fixed, .message = message };
    return f;
}

static int by_offset(const void *x, const void *y) {
    const size_t *a = x, *b = y;
    return (*a > *b) - (*a < *b);
}

/* Note what rewrites and comment-outs replace, for covered() */
static void note_cover(upgrade *u) {
    size_t n = 0;
    for (size_t k = 0; k < u->nfixes; k++) {
        const fix_rec *f = &u->fixes[k];
        if (f->fix.fixed && (f->fix.kind == OYL_FIX_SCALAR || f->fix.kind == OYL_FIX_MERGE) &&
            f->start < f->end)
            n++;
    }
    u->cover = malloc((n ? n : 1) * 2 * sizeof *u->cover);
    if (!u->cover) { u->oom = true; return; }
    for (size_t k = 0; k < u->nfixes; k++) {
        const fix_rec *f = &u->fixes[k];
        if (f->fix.fixed && (f->fix.kind == OYL_FIX_SCALAR || f->fix.kind == OYL_FIX_MERGE) &&
            f->start < f->end) {
            u->cover[2 * u->ncover] = f->start;
            u->cover[2 * u->ncover + 1] = f->end;
            u->ncover++;
        }
    }
    if (u->ncover) qsort(u->cover, u->ncover, 2 * sizeof *u->cover, by_offset);
}

/* Whether [start, end) lies in what a rewrite or comment-out replaced */
static bool covered(const upgrade *u, size_t start, size_t end) {
    size_t lo = 0, hi = u->ncover;
    while (lo < hi) {   /* the first range starting after `start` */
        size_t mid = (lo + hi) / 2;
        if (u->cover[2 * mid] <= start) lo = mid + 1; else hi = mid;
    }
    return lo > 0 && end <= u->cover[2 * (lo - 1) + 1];
}

/* ── The input's text ────────────────────────────────────── */

/* Where the text starts: past a UTF-8 byte order mark, as the scanner
 * takes it, so that the first line starts there */
static size_t text_start(const upgrade *u) {
    return u->len >= 3 && memcmp(u->in, "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;
}

static size_t line_start(const upgrade *u, size_t at) {
    size_t begin = text_start(u);
    while (at > begin && u->in[at - 1] != '\n' && u->in[at - 1] != '\r') at--;
    return at;
}

static size_t line_end(const upgrade *u, size_t at) {
    while (at < u->len && !oyl_is_break((uint8_t)u->in[at])) at++;
    return at;
}

/* Where the next token starts at or after `at`: past blanks, line breaks
 * and comments */
static size_t next_token(const upgrade *u, size_t at) {
    for (;;) {
        size_t from = at;
        while (at < u->len && oyl_is_blank_or_break((uint8_t)u->in[at])) at++;
        if (at == from || at == u->len || u->in[at] != '#') return at;
        at = line_end(u, at);
    }
}

/* Past the line break at `at` */
static size_t past_break(const upgrade *u, size_t at) {
    if (at < u->len && u->in[at] == '\r') at++;
    if (at < u->len && u->in[at] == '\n') at++;
    return at;
}

/* Where a scalar's text ends: before the blanks a plain one's end takes
 * in when a comment follows, and the line breaks and empty lines a block
 * scalar's takes in, which what replaces it needs after it */
static size_t token_end(const upgrade *u, size_t start, size_t end) {
    while (end > start && oyl_is_blank_or_break((uint8_t)u->in[end - 1])) end--;
    return end;
}

/* Where a scalar's own text starts, past its anchor and tag (and the
 * space, line breaks and comments after them) */
static size_t token_start(const upgrade *u, size_t at, size_t end) {
    const char *s = u->in;
    while (at < end && (s[at] == '&' || s[at] == '!')) {
        while (at < end && !oyl_is_blank_or_break((uint8_t)s[at])) at++;
        for (;;) {
            while (at < end && oyl_is_blank_or_break((uint8_t)s[at])) at++;
            if (at < end && s[at] == '#') {
                while (at < end && !oyl_is_break((uint8_t)s[at])) at++;
                continue;
            }
            break;
        }
    }
    return at;
}

static oyl_str explicit_tag(const oyl_tree *t, uint32_t i) {
    const oyl_node *n = &t->nodes[i];
    if (!n->props || n->kind == OYL_NODE_ALIAS) return (oyl_str){ NULL, 0 };
    const oyl_node_props *pr = &t->props[n->props];
    return pr->tag_len ? (oyl_str){ t->pool + pr->tag, pr->tag_len } : (oyl_str){ NULL, 0 };
}

static bool str_is(oyl_str s, const char *t) {
    size_t n = strlen(t);
    return s.len == n && memcmp(s.data, t, n) == 0;
}

/* ── Spellings ───────────────────────────────────────────── */

static void sput(upgrade *u, const char *s, size_t n) {
    if (!grow((void **)&u->scratch, &u->scap, u->slen + n + 1, 1)) { u->oom = true; return; }
    memcpy(u->scratch + u->slen, s, n);
    u->slen += n;
}

static void sputs(upgrade *u, const char *s) { sput(u, s, strlen(s)); }

/* A float both readers read back: the shortest digits, with a dot and a
 * signed exponent, as PyYAML needs */
static void put_float(upgrade *u, double f) {
    if (isnan(f)) { sputs(u, ".nan"); return; }
    if (isinf(f)) { sputs(u, f > 0 ? ".inf" : "-.inf"); return; }
    if (f == 0) { sputs(u, signbit(f) ? "-0.0" : "0.0"); return; }
    char d[24];
    int e;
    int n = oyl_shortest_digits(fabs(f), false, d, &e);
    if (f < 0) sputs(u, "-");
    if (e >= -5 && e < 16) {
        if (e >= 0) {
            if (n <= e + 1) {
                sput(u, d, (size_t)n);
                for (int i = n; i <= e; i++) sputs(u, "0");
                sputs(u, ".0");
            } else {
                sput(u, d, (size_t)e + 1);
                sputs(u, ".");
                sput(u, d + e + 1, (size_t)(n - e - 1));
            }
        } else {
            sputs(u, "0.");
            for (int i = 0; i < -e - 1; i++) sputs(u, "0");
            sput(u, d, (size_t)n);
        }
    } else {
        char ex[16];
        sput(u, d, 1);
        sputs(u, ".");
        if (n > 1) sput(u, d + 1, (size_t)n - 1); else sputs(u, "0");
        snprintf(ex, sizeof ex, "e%c%d", e < 0 ? '-' : '+', e < 0 ? -e : e);
        sputs(u, ex);
    }
}

/* Text in double quotes, escaped as both readers read it */
static void put_quoted(upgrade *u, oyl_str s) {
    sputs(u, "\"");
    const unsigned char *b = (const unsigned char *)s.data;
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = b[i];
        char esc[8];
        if (c == '"') sputs(u, "\\\"");
        else if (c == '\\') sputs(u, "\\\\");
        else if (c == '\n') sputs(u, "\\n");
        else if (c == '\t') sputs(u, "\\t");
        else if (c == '\r') sputs(u, "\\r");
        else if (c < 0x20 || c == 0x7F) { snprintf(esc, sizeof esc, "\\x%02X", c); sputs(u, esc); }
        else if (c == 0xC2 && i + 1 < s.len && b[i + 1] >= 0x80 && b[i + 1] <= 0x9F) {
            snprintf(esc, sizeof esc, "\\x%02X", b[i + 1]);   /* C1 controls, NEL among them */
            sputs(u, esc);
            i++;
        } else if (c == 0xE2 && i + 2 < s.len && b[i + 1] == 0x80 && (b[i + 2] == 0xA8 || b[i + 2] == 0xA9)) {
            sputs(u, b[i + 2] == 0xA8 ? "\\L" : "\\P");
            i += 2;
        } else if (c == 0xEF && i + 2 < s.len && b[i + 1] == 0xBB && b[i + 2] == 0xBF) {
            sputs(u, "\\uFEFF");
            i += 2;
        } else {
            sput(u, (const char *)b + i, 1);
        }
    }
    sputs(u, "\"");
}

/* How a document writes tag `tag` (yaml.org's) and a space: "!!int ",
 * unless the document gives !! another prefix */
static size_t tag_text(const oyl_tree *t, oyl_str tag, char *buf, size_t cap) {
    oyl_str h, pf;
    bool own = false;
    for (int i = 0; oyl_tree_tag_directive(t, i, &h, &pf); i++)
        if (str_is(h, "!!")) own = true;
    size_t pre = strlen("tag:yaml.org,2002:");
    int n = own ? snprintf(buf, cap, "!<%.*s> ", (int)tag.len, tag.data)
                : snprintf(buf, cap, "!!%.*s ", (int)(tag.len - pre), tag.data + pre);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

/* Does the text look like an octal or hex int, after a sign */
static bool looks_octal(oyl_str s) {
    size_t i = s.len && (s.data[0] == '-' || s.data[0] == '+') ? 1 : 0;
    if (i + 1 >= s.len || s.data[i] != '0') return false;
    char c = s.data[i + 1];
    return (c >= '0' && c <= '7') || c == '_' || c == 'o';
}

/* A sign, then 0x or 0o */
static bool signed_prefix(oyl_str s) {
    return s.len > 2 && (s.data[0] == '-' || s.data[0] == '+') && s.data[1] == '0' &&
           (s.data[2] == 'x' || s.data[2] == 'X' || s.data[2] == 'o' || s.data[2] == 'O');
}

static bool looks_hex(oyl_str s) {
    size_t i = s.len && (s.data[0] == '-' || s.data[0] == '+') ? 1 : 0;
    return i + 1 < s.len && s.data[i] == '0' && (s.data[i + 1] == 'x' || s.data[i + 1] == 'X');
}

/* A candidate spelling, in the scratch buffer: its text as read, style,
 * and the tag it adds (none if empty) */
typedef struct {
    oyl_scalar_style style;
    oyl_str          tag;
    size_t           value_at, value_len;   /* the text as read, in scratch */
} spelling;

/* Does every reader, and YAML 1.2, read the candidate in scratch as
 * `target`? `own` is the node's written tag, which stays */
static bool reads_as(upgrade *u, const spelling *sp, oyl_str own, const reading *target) {
    oyl_str text = { u->scratch + sp->value_at, sp->value_len };
    oyl_str tag = own.len ? own : sp->tag;
    for (int r = 0; r < u->nsrc; r++) {
        reading x = read_as(u, &u->src[r], text, sp->style, tag);
        if (!same(&x, target)) return false;
    }
    reading x = read_as(u, &u->core, text, sp->style, tag);
    return same(&x, target);
}

/* Find a spelling every reader reads as `target`, for scalar i of doc d
 * (written `text`, tagged `own`); the whole new text in the arena, or
 * false. `octal`: the target is the source's reading of an octal int.
 * `quoted`: the spelling stays in quotes, as a ':' follows the source's
 * quotes directly. */
static bool spell(upgrade *u, const oyl_tree *t, oyl_str text, oyl_str own, const reading *target,
                  bool octal, bool quoted, oyl_str *out) {
    const oyl_value *v = &target->key.value;
    oyl_str tag = target->key.tag;
    char num[64], plain[96];
    /* candidates: text, its style, the tag it adds */
    for (int c = 0; c < 4; c++) {
        u->slen = 0;
        spelling sp = { OYL_SCALAR_PLAIN, { NULL, 0 }, 0, 0 };
        bool any = true;
        switch (v->kind) {
        case OYL_VALUE_NULL:
            if (c > 0) return false;
            sputs(u, "null");
            break;
        case OYL_VALUE_BOOL:
            if (c > 0) return false;
            sputs(u, v->as.b ? "true" : "false");
            break;
        case OYL_VALUE_INT:
        case OYL_VALUE_UINT: {
            bool neg = v->kind == OYL_VALUE_INT && v->as.i < 0;
            unsigned long long m = v->kind == OYL_VALUE_UINT ? v->as.u
                                 : neg ? (unsigned long long)0 - (unsigned long long)v->as.i
                                       : (unsigned long long)v->as.i;
            if (c == 0 && octal && !neg) snprintf(num, sizeof num, "0o%llo", m);
            else if (c == 1 && octal && !neg && !own.len) { snprintf(num, sizeof num, "0o%llo", m); sp.tag = OYL_TAG_INT; }
            else if (c == 2 && looks_hex(text) && !neg) {
                /* the text without underscores, and without a sign: YAML
                 * 1.2's Core takes none before 0x. Not negative, it has a
                 * '-' only before a zero (-0x0), which is 0 without it
                 * (ClusterFuzzLite) */
                size_t k = 0;
                for (size_t i = 0; i < text.len && k + 1 < sizeof num; i++)
                    if (text.data[i] != '_' && text.data[i] != '+' && text.data[i] != '-')
                        num[k++] = text.data[i];
                num[k] = '\0';
            } else if (c == 3) snprintf(num, sizeof num, "%s%llu", neg ? "-" : "", m);
            else any = false;
            if (any) sputs(u, num);
            break;
        }
        case OYL_VALUE_FLOAT:
            if (c > 0) return false;
            put_float(u, v->as.f);
            break;
        default:   /* text */
            if (oyl_key_tag_eq(tag, OYL_TAG_TIMESTAMP)) {
                if (c > 0 || own.len) return false;
                sput(u, text.data, text.len);
                sp.tag = OYL_TAG_TIMESTAMP;
            } else if (oyl_key_tag_eq(tag, OYL_TAG_STR)) {
                if (c > 0) return false;
                put_quoted(u, v->as.s);
                sp.style = OYL_SCALAR_DOUBLE_QUOTED;
            } else if (oyl_key_tag_eq(tag, OYL_TAG_INT) && v->as.s.len > 2) {
                /* an int beyond 64 bits (canonical): the text without
                 * underscores or a '+' when it is hex, or in decimal, or in
                 * hex when not negative (no sign before 0x) */
                oyl_str b = v->as.s;
                bool neg = b.data[0] == '-', hex = b.data[1] == 'x';
                if (c == 0 && looks_hex(text) && !neg) {
                    for (size_t i = 0; i < text.len; i++)
                        if (text.data[i] != '_' && text.data[i] != '+') sput(u, text.data + i, 1);
                } else if (c == 1 && (!neg || !hex)) {
                    sputs(u, neg ? "-" : "");
                    sputs(u, hex ? "0x" : "");
                    sput(u, b.data + 2, b.len - 2);
                } else if (c > 1) {
                    return false;
                } else {
                    any = false;
                }
            } else {
                return false;
            }
        }
        if (!any) continue;
        if (u->oom) return false;
        /* in quotes, when a ':' follows: after plain text it is text too,
         * "false:x" one scalar, where '"Off":x' is a key and its value */
        oyl_str content = v->as.s;
        if (quoted && sp.style == OYL_SCALAR_PLAIN) {
            if (u->slen > sizeof plain) continue;
            memcpy(plain, u->scratch, u->slen);
            content = (oyl_str){ plain, u->slen };
            u->slen = 0;
            put_quoted(u, content);
            sp.style = OYL_SCALAR_DOUBLE_QUOTED;
            if (u->oom) return false;
        }
        /* what it reads as: a quoted one's content */
        size_t written = u->slen;
        if (sp.style == OYL_SCALAR_DOUBLE_QUOTED) {
            sput(u, content.data, content.len);
            sp.value_at = written;
            sp.value_len = content.len;
        } else {
            sp.value_at = 0;
            sp.value_len = written;
        }
        if (u->oom) return false;
        if (!reads_as(u, &sp, own, target)) continue;
        /* the new text: the added tag, then the spelling */
        char tb[64];
        size_t tl = sp.tag.len ? tag_text(t, sp.tag, tb, sizeof tb) : 0;
        char *d = oyl_arena_alloc(u->arena, tl + written + 1, 1);
        if (!d) { u->oom = true; return false; }
        memcpy(d, tb, tl);
        memcpy(d + tl, u->scratch, written);
        d[tl + written] = '\0';
        *out = (oyl_str){ d, tl + written };
        return true;
    }
    return false;
}

/* A reading, for a message */
static const char *describe(upgrade *u, const reading *r, char *buf, size_t cap) {
    const oyl_value *v = &r->key.value;
    if (!r->ok) return "an error";
    if (oyl_key_tag_eq(r->key.tag, OYL_TAG_TIMESTAMP)) return "a timestamp";
    switch (v->kind) {
    case OYL_VALUE_NULL: return "null";
    case OYL_VALUE_BOOL: return v->as.b ? "true" : "false";
    case OYL_VALUE_INT:  snprintf(buf, cap, "%lld", (long long)v->as.i); return buf;
    case OYL_VALUE_UINT: snprintf(buf, cap, "%llu", (unsigned long long)v->as.u); return buf;
    case OYL_VALUE_FLOAT: {
        u->slen = 0;
        put_float(u, v->as.f);
        size_t n = u->slen < cap - 1 ? u->slen : cap - 1;
        if (u->scratch && n) memcpy(buf, u->scratch, n);
        buf[n] = '\0';
        return buf;
    }
    default: {   /* text: an int beyond 64 bits as its digits, a string quoted */
        oyl_str b = v->as.s;
        if (oyl_key_tag_eq(r->key.tag, OYL_TAG_INT) && !r->vague && b.len > 2) {
            int n = b.len - 2 > 40 ? 40 : (int)(b.len - 2);
            snprintf(buf, cap, "%s%s%.*s%s", b.data[0] == '-' ? "-" : "", b.data[1] == 'x' ? "0x" : "", n,
                     b.data + 2, b.len - 2 > 40 ? "..." : "");
            return buf;
        }
        int n = v->as.s.len > 40 ? 40 : (int)v->as.s.len;
        bool number = oyl_key_tag_eq(r->key.tag, OYL_TAG_INT) || oyl_key_tag_eq(r->key.tag, OYL_TAG_FLOAT);
        snprintf(buf, cap, number ? "%.*s%s" : "\"%.*s%s\"", n, v->as.s.data, v->as.s.len > 40 ? "..." : "");
        return buf;
    }
    }
}

/* ── Scalars ─────────────────────────────────────────────── */

static const char *src_name(const upgrade *u) {
    return u->nsrc == 2 ? "PyYAML and go-yaml v2" : u->src[0].name;
}

static bool mergeable(const oyl_tree *t, uint32_t m, uint32_t v);
static bool chomp_keeps_text(const upgrade *u, const oyl_node *n);

/* A plain scalar in a flow collection, its text input[tok, end): where
 * libyaml's scanner reads it otherwise than YAML 1.2, why, else NULL. In
 * flow, a '?' or ':' starting a token is an indicator to it, whatever
 * follows; and to go-yaml v2's (an older libyaml's), a ':' ends a plain
 * scalar only before a blank, so it takes in one a ',', ']' or '}' follows. */
static const char *flow_token(const upgrade *u, size_t tok, size_t end) {
    char c = u->in[tok];
    if ((c == '?' || c == ':') && tok + 1 < u->len && !oyl_is_blank_or_break((uint8_t)u->in[tok + 1]))
        return c == '?' ? "a '?' starting plain text in a flow collection: PyYAML and go-yaml v2 read a key "
                          "indicator, YAML 1.2 text: left"
                        : "a ':' starting plain text in a flow collection: PyYAML and go-yaml v2 read a value "
                          "indicator, YAML 1.2 text: left";
    bool go = false;
    for (int r = 0; r < u->nsrc; r++) go |= u->src[r].schema == oyl_schema_goyaml2();
    if (!go) return NULL;
    size_t p = end;
    while (p < u->len && oyl_is_blank_or_break((uint8_t)u->in[p])) p++;
    if (p + 1 < u->len && u->in[p] == ':' && !oyl_is_blank_or_break((uint8_t)u->in[p + 1]))
        return "a ':' after plain text in a flow collection, with no blank after it: go-yaml v2 reads it as "
               "part of the text, YAML 1.2 as a value indicator: left";
    return NULL;
}

/* NEL, LS or PS at input[i]: its length, else 0 */
static size_t odd_break(const upgrade *u, size_t i) {
    const unsigned char *s = (const unsigned char *)u->in;
    if (i + 1 < u->len && s[i] == 0xC2 && s[i + 1] == 0x85) return 2;
    if (i + 2 < u->len && s[i] == 0xE2 && s[i + 1] == 0x80 && (s[i + 2] == 0xA8 || s[i + 2] == 0xA9)) return 3;
    return 0;
}

/* NEL, LS and PS are line breaks to PyYAML and go-yaml v2 (libyaml)
 * wherever they are: folded or kept in a scalar as a line break is, and
 * ending a comment, so the rest of its line is read. YAML 1.2 reads each
 * as a character. None can be written so all read it alike: each is
 * reported, the scalar holding it left. */
static void odd_breaks(upgrade *u) {
    size_t k = 0;
    uint32_t i = 0;
    for (size_t o = 0; o < u->len && !u->oom; o++) {
        size_t w = (unsigned char)u->in[o] >= 0xC2 ? odd_break(u, o) : 0;
        if (!w || !u->ndocs) continue;
        while (k + 1 < u->ndocs && u->docs[k + 1].tree->base <= o) {
            k++;
            i = 0;
        }
        doc *d = &u->docs[k];
        const oyl_tree *t = d->tree;
        if (!d->left) {
            while (i < t->len && (t->nodes[i].kind != OYL_NODE_SCALAR || t->base + t->nodes[i].end <= o)) i++;
            bool in = i < t->len && t->base + t->nodes[i].start <= o;
            if (in) {
                d->plan[i].what = N_SKIP;
                d->plan[i].told = true;
            }
            const char *name = w == 2 ? "NEL (U+0085)" : u->in[o + 2] == '\xA8' ? "LS (U+2028)" : "PS (U+2029)";
            add_fix(u, OYL_FIX_BREAK, o, o + w, (oyl_str){ NULL, 0 }, false,
                    keepf(u, in ? "a %s in a scalar: PyYAML and go-yaml v2 read a line break, YAML 1.2 the "
                                  "character: left"
                                : "a %s: PyYAML and go-yaml v2 read a line break (one ends a comment), YAML 1.2 "
                                  "the character: left", name));
        }
        o += w - 1;
    }
}

/* Decide scalar i of doc d: rewrite it, or report it, or nothing */
static void decide_one(upgrade *u, doc *d, uint32_t i) {
    const oyl_tree *t = d->tree;
    const oyl_node *n = &t->nodes[i];
    node_plan *pl = &d->plan[i];
    oyl_str text = oyl_node_text(t, i);
    oyl_str own = explicit_tag(t, i);
    oyl_scalar_style style = (oyl_scalar_style)n->style;
    bool is_key = (n->flags & OYL_NODE_KEY) != 0;

    /* a plain scalar in a flow collection that libyaml's scanner, and so
     * PyYAML and go-yaml v2, takes otherwise than YAML 1.2: left */
    if (style == OYL_SCALAR_PLAIN && text.len && n->parent && (t->nodes[i - n->parent].flags & OYL_NODE_FLOW)) {
        size_t tok = token_start(u, t->base + n->start, t->base + n->end);
        const char *why = flow_token(u, tok, token_end(u, tok, t->base + n->end));
        if (why) {
            pl->what = N_SKIP;
            add_fix(u, OYL_FIX_SCALAR, tok, token_end(u, tok, t->base + n->end), (oyl_str){ NULL, 0 }, false, why);
            return;
        }
    }

    reading s[2], c = read_as(u, &u->core, text, style, own);
    memset(s, 0, sizeof s);
    for (int r = 0; r < u->nsrc; r++) s[r] = read_as(u, &u->src[r], text, style, own);
    /* one its tag rejects errs in the source already. The reader unknown,
     * the other may read it still, and otherwise than YAML 1.2: reported */
    for (int r = 0; r < u->nsrc; r++)
        if (!s[r].ok) {
            pl->what = N_SKIP;
            /* ... or as the block scalar ending the input, which YAML 1.2
             * gives a final line feed: chomp() strips it when it keeps the
             * value, but gives it the line feed only if every reader reads
             * that alike */
            size_t tok = token_start(u, t->base + n->start, t->base + n->end);
            bool eof = (style == OYL_SCALAR_LITERAL || style == OYL_SCALAR_FOLDED) && tok == u->eof_at &&
                       chomp_keeps_text(u, n);
            if (u->nsrc == 2 && s[1 - r].ok && (!same(&s[1 - r], &c) || eof)) {
                char b1[64], b2[64];
                add_fix(u, OYL_FIX_SCALAR, tok, token_end(u, tok, t->base + n->end), (oyl_str){ NULL, 0 },
                        false, keepf(u, "PyYAML: %s; go-yaml v2: %s: name the dialect to fix this",
                                     describe(u, &s[0], b1, sizeof b1), describe(u, &s[1], b2, sizeof b2)));
            }
            return;
        }
    pl->what = N_SAME;
    pl->expect = s[0].key;
    /* << stays, as the user decided. One that merges no mapping, which
     * PyYAML refuses, is an ordinary key: a !!merge one in its dialect, the
     * key "<<" in YAML 1.2's, so a '<<' beside it is another key to one and
     * the same to the other. */
    for (int r = 0; r < u->nsrc; r++)
        if (oyl_key_tag_eq(s[r].key.tag, OYL_TAG_MERGE)) {
            pl->what = N_SKIP;
            if (is_key && !mergeable(t, i - n->parent, i + n->span)) {
                size_t tok = token_start(u, t->base + n->start, t->base + n->end);
                add_fix(u, OYL_FIX_SCALAR, tok, token_end(u, tok, t->base + n->end), (oyl_str){ NULL, 0 },
                        false, "a << that merges no mapping: PyYAML refuses it, and YAML 1.2 reads "
                               "the key \"<<\": left");
            }
            return;
        }

    bool agree = u->nsrc == 1 || same(&s[0], &s[1]);
    /* a sign before 0x or 0o: an int to every reader here, text to YAML
     * 1.2.2's Core, so written otherwise (in decimal) */
    bool sign_prefix = agree && same(&s[0], &c) && signed_prefix(text) &&
                       oyl_key_tag_eq(c.key.tag, OYL_TAG_INT);
    if (agree && same(&s[0], &c) && !sign_prefix) return;

    size_t base = t->base;
    size_t tok = token_start(u, base + n->start, base + n->end);
    size_t end = token_end(u, tok, base + n->end);
    char b1[64], b2[64], b3[64];
    pl->what = N_SKIP;
    for (int r = 0; r < u->nsrc; r++)
        if (oyl_key_tag_eq(s[r].key.tag, OYL_TAG_VALUE)) {
            add_fix(u, OYL_FIX_SCALAR, tok, end, (oyl_str){ NULL, 0 }, false,
                    "YAML 1.1's = key has no YAML 1.2 spelling: left");
            return;
        }

    const reading *target;
    const char *why;
    if (!agree) {
        if (is_key && !(u->flags & OYL_UPGRADE_KEYS_KEEP_VALUE) && c.ok) {
            target = &c;
            why = keepf(u, "PyYAML: %s; go-yaml v2: %s; YAML 1.2: %s; the text kept",
                        describe(u, &s[0], b1, sizeof b1), describe(u, &s[1], b2, sizeof b2),
                        describe(u, &c, b3, sizeof b3));
        } else {
            add_fix(u, OYL_FIX_SCALAR, tok, end, (oyl_str){ NULL, 0 }, false,
                    keepf(u, "PyYAML: %s; go-yaml v2: %s: name the dialect to fix this",
                          describe(u, &s[0], b1, sizeof b1), describe(u, &s[1], b2, sizeof b2)));
            return;
        }
    } else if (sign_prefix) {
        target = &s[0];
        why = keepf(u, "%s and YAML 1.2: %s, but YAML 1.2.2's Core reads a string, as it takes no sign "
                       "before 0x or 0o", src_name(u), describe(u, &s[0], b1, sizeof b1));
    } else {
        bool keep_src = is_key ? (u->flags & OYL_UPGRADE_KEYS_KEEP_VALUE) != 0
                               : !(u->flags & OYL_UPGRADE_VALUES_KEEP_TEXT);
        if (!c.ok) {
            keep_src = true;
            why = keepf(u, "%s: %s; YAML 1.2 rejects it: the value kept", src_name(u),
                        describe(u, &s[0], b1, sizeof b1));
        } else {
            why = keepf(u, "%s: %s; YAML 1.2: %s; %s", src_name(u), describe(u, &s[0], b1, sizeof b1),
                        describe(u, &c, b2, sizeof b2),
                        keep_src ? "the value kept" : is_key ? "the text kept" : "YAML 1.2's reading kept");
        }
        target = keep_src ? &s[0] : &c;
    }
    if (u->oom) return;
    bool octal = target == &s[0] && (target->key.value.kind == OYL_VALUE_INT) && looks_octal(text);
    /* a flow key's ':' may follow its quotes directly ("[!!bool "Off":x]"),
     * or after blanks, breaks and comments ("{!!bool 'y' :x}"); unless a
     * blank, a break or the collection's end follows it, plain text there
     * would take it in */
    size_t colon = style != OYL_SCALAR_PLAIN ? next_token(u, end) : u->len, after = colon + 1;
    bool quoted = colon < u->len && u->in[colon] == ':' && after < u->len &&
                  !oyl_is_blank_or_break((uint8_t)u->in[after]) && u->in[after] != ',' &&
                  u->in[after] != ']' && u->in[after] != '}';
    oyl_str spelled;
    if (!spell(u, t, text, own, target, octal, quoted, &spelled)) {
        if (!u->oom)
            add_fix(u, OYL_FIX_SCALAR, tok, end, (oyl_str){ NULL, 0 }, false,
                    keepf(u, "%s; no spelling every reader reads so: left", why));
        return;
    }
    if (!add_fix(u, OYL_FIX_SCALAR, tok, end, spelled, true, why)) return;
    pl->what = N_CHANGED;
    pl->fix = u->nfixes;
    pl->expect = target->key;
}

static void decide(upgrade *u, doc *d, uint32_t i) {
    if (d->plan[i].told) return;   /* left already: it holds a NEL (odd_breaks) */
    size_t had = u->nfixes;
    decide_one(u, d, i);
    if (d->plan[i].what == N_SKIP && u->nfixes > had) d->plan[i].told = true;
}

/* Undo k's rewrite, which would change how many keys its mapping has */
static void undo_rewrite(upgrade *u, doc *d, uint32_t k, const char *why) {
    u->nundone++;
    fix_rec *r = &u->fixes[d->plan[k].fix - 1];
    r->fix.fixed = false;
    r->fix.after = (oyl_str){ "", 0 };
    r->fix.message = keepf(u, "%s; left, as %s", r->fix.message, why);
    d->plan[k].what = N_SKIP;
    d->plan[k].told = true;
}

/* ── Merges ──────────────────────────────────────────────── */

/* What a << with value v merges: the first of its items, and how many */
static uint32_t merge_items(const oyl_tree *t, uint32_t v, uint32_t *first) {
    v = oyl_node_target(t, v);
    bool seq = t->nodes[v].kind == OYL_NODE_SEQUENCE;
    *first = seq ? v + 1 : v;
    return seq ? t->nodes[v].len : 1;
}

/* Can value v of a << in mapping m be merged: a mapping, or a sequence of
 * them (through aliases), none of them m or a mapping holding it? As a
 * tree has it, but for an alias to a sequence, which merges() settles. A
 * << whose value can't is an ordinary key. */
static bool mergeable(const oyl_tree *t, uint32_t m, uint32_t v) {
    const oyl_node *nodes = t->nodes;
    uint32_t c, count = merge_items(t, v, &c);
    for (uint32_t i = 0; i < count; i++, c += nodes[c].span) {
        uint32_t s = oyl_node_target(t, c);
        if (nodes[s].kind != OYL_NODE_MAPPING || (s <= m && m < s + nodes[s].span)) return false;
    }
    return true;
}

/* Scalar n (or an alias to one) as a key: its tag and value, as trees
 * compare keys */
static oyl_key key_of(const oyl_tree *t, uint32_t n) {
    uint32_t s = oyl_node_target(t, n);
    oyl_str text = oyl_node_text(t, s);
    oyl_value v;
    oyl_status st = oyl_node_value(t, s, &v);
    oyl_key k;
    oyl_key_of(&k, t->schema, oyl_node_tag(t, s), text, st, &v);
    return k;
}

/* The merge checks spend from a budget, as the tree's merges do, so that a
 * file can't make them take time as the square of its size: past it, the
 * upgrade is OYL_ERR_LIMIT, never a check skipped. False then. */
static bool spend(upgrade *u, uint64_t n, size_t at) {
    if (u->budget >= n) {
        u->budget -= n;
        return true;
    }
    if (!u->limit) u->limit_at = at;
    u->limit = true;
    u->budget = 0;
    return false;
}

/* A key of mapping `map`, a scalar's `key` or collection `node`, hashed */
static uint64_t mkey_hash(upgrade *u, uint32_t map, uint32_t node, const oyl_key *key) {
    const oyl_hash_key *hk = oyl_parser_hash_key(u->p);
    uint64_t h = key ? oyl_key_hash(hk, key) : oyl_hash_u64(hk, node);
    return h ^ (map * 0x9E3779B97F4A7C15u);
}

/* Mapping m's keys, merges applied, into the table, once */
static bool hash_keys(upgrade *u, const oyl_tree *t, uint32_t m) {
    if (u->mhashed[m]) return true;
    const oyl_pair *pairs;
    size_t n;
    oyl_arena_reset(u->tmp);
    oyl_status st = oyl_node_entries(t, m, 0, u->tmp, &pairs, &n);
    if (st == OYL_ERR_MEMORY) u->oom = true;
    if (st == OYL_ERR_LIMIT) spend(u, UINT64_MAX, t->base + t->nodes[m].start);
    if (st != OYL_OK || !spend(u, n, t->base + t->nodes[m].start)) return false;
    if (!u->mkeys_cap || (u->mkeys_len + n) * 2 > u->mkeys_cap) {
        size_t nc = u->mkeys_cap ? u->mkeys_cap : 64;
        while ((u->mkeys_len + n) * 2 > nc) nc *= 2;
        mkey *nt = malloc(nc * sizeof *nt);
        if (!nt) { u->oom = true; return false; }
        memset(nt, 0xff, nc * sizeof *nt);
        for (size_t i = 0; i < u->mkeys_cap; i++) {
            mkey e = u->mkeys[i];
            if (e.map == UINT32_MAX) continue;
            uint32_t s = oyl_node_target(t, e.node);
            oyl_key k;
            bool scalar = t->nodes[s].kind == OYL_NODE_SCALAR;
            if (scalar) k = key_of(t, s);
            size_t j = mkey_hash(u, e.map, s, scalar ? &k : NULL) & (nc - 1);
            while (nt[j].map != UINT32_MAX) j = (j + 1) & (nc - 1);
            nt[j] = e;
        }
        free(u->mkeys);
        u->mkeys = nt;
        u->mkeys_cap = nc;
    }
    for (size_t i = 0; i < n; i++) {
        uint32_t s = oyl_node_target(t, pairs[i].key);
        oyl_key k;
        bool scalar = t->nodes[s].kind == OYL_NODE_SCALAR;
        if (scalar) k = key_of(t, s);
        size_t j = mkey_hash(u, m, s, scalar ? &k : NULL) & (u->mkeys_cap - 1);
        while (u->mkeys[j].map != UINT32_MAX) j = (j + 1) & (u->mkeys_cap - 1);
        u->mkeys[j] = (mkey){ m, s };
        u->mkeys_len++;
    }
    u->mhashed[m] = 1;
    return true;
}

/* Has mapping m, its merges applied, the key `key`, or if that's NULL the
 * collection `coll`? By its keys, hashed once. */
static bool has_key(upgrade *u, const oyl_tree *t, uint32_t m, const oyl_key *key, uint32_t coll) {
    if (!hash_keys(u, t, m) || !spend(u, 1, t->base + t->nodes[m].start)) return false;
    size_t j = mkey_hash(u, m, coll, key) & (u->mkeys_cap - 1);
    for (; u->mkeys[j].map != UINT32_MAX; j = (j + 1) & (u->mkeys_cap - 1)) {
        mkey e = u->mkeys[j];
        if (e.map != m) continue;
        if (!key) {
            if (e.node == coll) return true;
        } else if (t->nodes[e.node].kind == OYL_NODE_SCALAR) {
            oyl_key k = key_of(t, e.node);
            if (oyl_key_cmp(&k, key) == 0) return true;
        }
    }
    return false;
}

/* Is key k found in what merge value v merges in? As trees compare keys:
 * scalars by tag and value, collections by node, so a collection is met
 * again only through an alias. */
static bool merged_in(upgrade *u, const oyl_tree *t, uint32_t v, uint32_t k) {
    uint32_t target = oyl_node_target(t, k);
    oyl_key form;
    const oyl_key *key = NULL;
    if (t->nodes[target].kind == OYL_NODE_SCALAR) {
        form = key_of(t, target);
        key = &form;
    }
    uint32_t c, count = merge_items(t, v, &c);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t s = oyl_node_target(t, c);
        if (t->nodes[s].kind == OYL_NODE_MAPPING && has_key(u, t, s, key, target)) return true;
        c += t->nodes[c].span;
    }
    return false;
}

/* Was key k of mapping m's `?` on an earlier line? From the last node with
 * text, and the end of each collection holding it, to the key are only
 * indicators and comments. A mapping before the key may end in a `?` of
 * its own, after its last node with text (`n:\n a:\n ?\nn:`): that one
 * isn't the key's. */
static bool question_above(const upgrade *u, const oyl_tree *t, uint32_t m, uint32_t k, size_t from) {
    uint32_t p = k - 1;
    while (p > m && t->nodes[p].start == t->nodes[p].end) p--;
    size_t at = p == m ? t->nodes[m].start : t->nodes[p].end;
    for (uint32_t q = p; q > m && t->nodes[q].parent; q -= t->nodes[q].parent)
        if (t->nodes[q].end > at) at = t->nodes[q].end;
    for (size_t i = t->base + at; i < from; i++) {
        if (u->in[i] == '?') return true;
        if (u->in[i] == '#') i = line_end(u, i);
    }
    return false;
}

static bool empty_key(const oyl_tree *t, uint32_t k) {
    const oyl_node *n = &t->nodes[k];
    return n->kind == OYL_NODE_SCALAR && n->style == OYL_SCALAR_PLAIN && !oyl_node_text(t, k).len;
}

/* Comment out pair (k, v) of block mapping m, line by line, if it has its
 * lines to itself and no anchor; false if it can't be. A `?` stays with its
 * pair, and one without a `:` mustn't get the next pair's: an empty key
 * may have a `?` above it, and one after this pair may be that `:`. So
 * those are never commented out, and upgrading again finds the same. A pair
 * follows this one, the `<<` at the latest. */
static bool comment_out(upgrade *u, doc *d, uint32_t m, uint32_t k, uint32_t v) {
    const oyl_tree *t = d->tree;
    size_t base = t->base;
    size_t from = line_start(u, base + t->nodes[k].start);
    for (size_t i = from; i < base + t->nodes[k].start; i++)
        if (u->in[i] != ' ') return false;
    if (empty_key(t, k) || empty_key(t, v + t->nodes[v].span) || question_above(u, t, m, k, from))
        return false;
    size_t last = base + t->nodes[v].end;
    if (base + t->nodes[k].end > last) last = base + t->nodes[k].end;
    /* a block scalar's end takes in the empty lines after it */
    while (last > from && oyl_is_blank_or_break((uint8_t)u->in[last - 1])) last--;
    size_t to = line_end(u, last);
    for (size_t i = last; i < to; i++) {
        if (u->in[i] == '#') break;
        if (!oyl_is_blank((uint8_t)u->in[i])) return false;
    }
    for (uint32_t x = k; x < v + t->nodes[v].span; x++)
        if (t->nodes[x].props && t->nodes[x].kind != OYL_NODE_ALIAS &&
            t->props[t->nodes[x].props].anchor_len)
            return false;
    /* a quoted scalar may hold what no comment can: a DEL, a C1 control, U+FFFE */
    for (size_t i = from; i < to; i++)
        if (oyl_is_control((uint8_t)u->in[i]) && !oyl_is_break((uint8_t)u->in[i])) return false;
    if (oyl_find_unprintable(u->in + from, to - from) < to - from) return false;
    /* nor a NEL, LS or PS, which ends a comment to libyaml */
    for (size_t i = from; i < to; i++)
        if (odd_break(u, i)) return false;
    /* "# " before each line's first character */
    u->slen = 0;
    size_t i = from;
    while (i < to) {
        size_t e = line_end(u, i);
        size_t c = i;
        while (c < e && oyl_is_blank((uint8_t)u->in[c])) c++;
        sput(u, u->in + i, c - i);
        if (c < e) sputs(u, "# ");
        sput(u, u->in + c, e - c);
        size_t nx = e < to ? past_break(u, e) : e;
        sput(u, u->in + e, nx - e);
        i = nx;
    }
    if (u->oom) return false;
    add_fix(u, OYL_FIX_MERGE, from, to, keep(u, u->scratch, u->slen), true,
            "go-yaml v2's merge overrides this key, YAML 1.2's doesn't: commented out, "
            "as go-yaml v2 read it");
    for (uint32_t x = k; x < v + t->nodes[v].span; x++) d->plan[x].what = N_REMOVED;
    return true;
}

/* Keys written before a << whose merge has them: go-yaml v2 reads the
 * merged value, PyYAML and YAML 1.2 the written one. Each key is looked up
 * in the mappings each later << merges, by their keys hashed once, as
 * go-yaml v2 has them: with the reader unknown, in its tree (go_in), as
 * PyYAML's may part keys go-yaml v2 makes one (2001-01-01 and
 * "2001-01-01", found by testing). */
static void merges(upgrade *u, doc *d, uint32_t m) {
    const oyl_tree *t = d->tree;
    const oyl_tree *gt = u->go_in ? u->go_in[d - u->docs] : NULL;
    const oyl_tree *lt = gt && gt->len == t->len ? gt : t;
    const oyl_node *nodes = t->nodes;
    uint32_t npairs = nodes[m].len;
    /* the << pairs' keys, usually none: then nothing to do */
    size_t nmk = 0;
    for (uint32_t pi = 0, k = m + 1; pi < npairs; pi++) {
        uint32_t v = k + nodes[k].span;
        if (oyl_tree_merge_key(t, k) && mergeable(t, m, v)) {
            /* go-yaml v2 rejects the merge of an alias to a sequence, which
             * YAML's merge takes: nothing to keep, left */
            if (nodes[v].kind == OYL_NODE_ALIAS && nodes[oyl_node_target(t, v)].kind == OYL_NODE_SEQUENCE) {
                add_fix(u, OYL_FIX_MERGE, t->base + nodes[k].start, t->base + nodes[v].end, (oyl_str){ NULL, 0 },
                        false, "go-yaml v2 rejects a merge of an alias to a sequence, YAML's merge takes it: left");
                d->plan[m].what = N_SKIP;
                return;
            }
            if (!grow((void **)&u->mk, &u->mk_cap, nmk + 1, sizeof *u->mk)) {
                u->oom = true;
                return;
            }
            u->mk[nmk++] = k;
        }
        k = v + nodes[v].span;
    }
    if (!nmk) return;
    uint32_t last_mk = u->mk[nmk - 1];
    size_t later = 0;   /* the first << after the key */
    uint32_t k = m + 1;
    for (uint32_t pi = 0; pi < npairs && k < last_mk && !u->oom && !u->limit; pi++) {
        uint32_t v = k + nodes[k].span;
        uint32_t next = v + nodes[v].span;
        while (later < nmk && u->mk[later] <= k) later++;
        if (!(oyl_tree_merge_key(t, k) && mergeable(t, m, v))) {
            bool over = false;
            for (size_t j = later; j < nmk && !over && !u->limit; j++)
                over = merged_in(u, lt, u->mk[j] + nodes[u->mk[j]].span, k);
            if (u->oom || u->limit) return;
            if (over) {
                size_t at = t->base + nodes[k].start, to = t->base + nodes[v].end;
                if (to < at) to = at;
                if (u->merge_disagree) {
                    add_fix(u, OYL_FIX_MERGE, at, to, (oyl_str){ NULL, 0 }, false,
                            "PyYAML reads this key, go-yaml v2 the value its merge brings: "
                            "name the dialect to fix this");
                    d->plan[m].what = N_SKIP;
                } else if (!(nodes[m].flags & OYL_NODE_FLOW) && comment_out(u, d, m, k, v)) {
                    /* done */
                } else if (!u->oom) {
                    add_fix(u, OYL_FIX_MERGE, at, to, (oyl_str){ NULL, 0 }, false,
                            "go-yaml v2's merge overrides this key, YAML 1.2's doesn't, and it "
                            "can't be commented out (it shares a line, holds an anchor or a character no comment can, or hangs on a ?): left");
                    d->plan[m].what = N_SKIP;
                }
            }
        }
        k = next;
    }
}

/* The mappings mapping m merges and not yet seen: onto the stack, each once.
 * Returns the last << of m that merges. */
static uint32_t push_merged(const oyl_tree *t, uint32_t m, uint32_t walk, uint32_t *seen, uint32_t *stack,
                            uint32_t *sp) {
    const oyl_node *nodes = t->nodes;
    uint32_t last = 0;
    for (uint32_t pi = 0, k = m + 1; pi < nodes[m].len; pi++) {
        uint32_t v = k + nodes[k].span;
        if (oyl_tree_merge_key(t, k) && mergeable(t, m, v)) {
            uint32_t c, count = merge_items(t, v, &c);
            for (uint32_t i = 0; i < count; i++, c += nodes[c].span) {
                uint32_t s = oyl_node_target(t, c);
                if (seen[s] != walk) {
                    seen[s] = walk;
                    stack[(*sp)++] = s;
                }
            }
            last = k;
        }
        k = v + nodes[v].span;
    }
    return last;
}

/* ── Keys a rewrite would join ───────────────────────────── */

/* A rewrite stays only if each reader of the source sees as many keys as
 * before, among all a mapping ends up with, written or merged: it neither
 * joins two nor parts one, as a key set twice is the file's mistake to mend.
 * Comparing them pair by pair spends time as the square of the keys, for
 * each mapping that merges them, and a file picks those: so each reading of
 * a key gets a number, once, under the secret hash key, and a mapping takes
 * one pass. */
#define NO_READING UINT32_MAX

/* A key's readings, as numbers */
typedef struct {
    uint32_t src[2], core;   /* NO_READING: its tag rejects it, or no such reader */
    uint32_t after;          /* what it's rewritten to, if it is, */
    uint32_t after_src[2];   /* and that as reader r reads a key */
    bool     known;
    uint8_t  folded[2];      /* reader r reads it as its text (1) or bytes (2), its tag aside
                              * (go-yaml v2), or as Python compares it (3, PyYAML) */
    bool     joined;         /* reported by joined_keys */
} key_nums;

/* A reading, and the last pass over a mapping that met it */
typedef struct {
    oyl_key  key;
    uint64_t pass;
    uint32_t first;     /* the key that pass met it on first */
    bool     parted;    /* and one the source reads as another */
    uint64_t from[2];   /* the last pass a key was read so by reader r */
    uint32_t to[2];     /* what that key will read as, to reader r */
    bool     split[2];  /* and another read so will read otherwise */
    uint64_t jpass;     /* the last mapping joined_keys met it in, */
    uint32_t jout;      /* what the first key read so there reads as in YAML 1.2, */
    uint32_t jkey;      /* and that key */
} read_num;

typedef struct {
    upgrade            *u;
    const oyl_hash_key *hk;
    read_num           *nums;     /* the index is the number */
    size_t              len, cap;
    uint32_t           *table;    /* a number plus one, by hash */
    size_t              tcap;
    key_nums           *by_node;
    uint32_t           *seen, *stack, *list;
    uint32_t            walk;      /* push_merged's, one for each mapping_clashes */
    uint64_t            pass, jpass;
    bool                join[2];   /* joined_keys for reader r: PyYAML, or go-yaml v2 with tags */
} clash_check;

static uint32_t number_of(clash_check *c, const oyl_key *key) {
    if (c->len * 2 + 2 > c->tcap) {
        size_t nt = c->tcap ? c->tcap * 2 : 64;
        uint32_t *t = calloc(nt, sizeof *t);
        if (!t) { c->u->oom = true; return NO_READING; }
        for (size_t i = 0; i < c->len; i++) {
            size_t j = oyl_key_hash(c->hk, &c->nums[i].key) & (nt - 1);
            while (t[j]) j = (j + 1) & (nt - 1);
            t[j] = (uint32_t)i + 1;
        }
        free(c->table);
        c->table = t;
        c->tcap = nt;
    }
    size_t i = oyl_key_hash(c->hk, key) & (c->tcap - 1);
    for (; c->table[i]; i = (i + 1) & (c->tcap - 1))
        if (oyl_key_cmp(&c->nums[c->table[i] - 1].key, key) == 0) return c->table[i] - 1;
    if (!grow((void **)&c->nums, &c->cap, c->len + 1, sizeof *c->nums)) {
        c->u->oom = true;
        return NO_READING;
    }
    c->nums[c->len] = (read_num){ .key = *key };
    c->table[i] = (uint32_t)++c->len;
    return (uint32_t)c->len - 1;
}

/* A scalar reader r reads as `k` (read_as), as a key: go-yaml v2 reads a
 * key of a tag it doesn't resolve as its text, a !!binary one as its bytes
 * (oyl_goyaml2_key), and PyYAML compares keys as Python does, true, 1 and
 * 1.0 one (oyl_pyyaml_key). *folded, if given, says which. */
static oyl_key as_key(const reader *r, oyl_key k, uint8_t *folded) {
    if (r->schema->tagged == OYL_TAGGED_GOYAML2) {
        if (k.value.kind == OYL_VALUE_STR && oyl_goyaml2_key(&k, r->schema, k.tag, k.value.as.s) && folded)
            *folded = k.value.kind == OYL_VALUE_BASE64 ? 2 : 1;
    } else if (r->schema->tagged == OYL_TAGGED_PYYAML) {
        oyl_key was = k;
        oyl_pyyaml_key(&k);
        if (folded && oyl_key_cmp(&was, &k) != 0) *folded = 3;
    }
    return k;
}

/* Key k as reader r reads it, numbered */
static uint32_t number_read(clash_check *c, const reader *r, const oyl_tree *t, uint32_t k,
                            uint8_t *folded) {
    reading x = read_as(c->u, r, oyl_node_text(t, k), (oyl_scalar_style)t->nodes[k].style, explicit_tag(t, k));
    if (!x.ok) return NO_READING;
    oyl_key key = as_key(r, x.key, folded);
    return number_of(c, &key);
}

static const key_nums *nums_of(clash_check *c, const doc *d, uint32_t k) {
    key_nums *x = &c->by_node[k];
    if (x->known) return x;
    upgrade *u = c->u;
    x->known = true;
    x->src[0] = x->src[1] = NO_READING;
    for (int r = 0; r < u->nsrc; r++) x->src[r] = number_read(c, &u->src[r], d->tree, k, &x->folded[r]);
    x->core = number_read(c, &u->core, d->tree, k, NULL);
    /* rewritten, every reader reads it as expected (spell), as a key as each reads one */
    bool changed = d->plan[k].what == N_CHANGED;
    x->after = changed ? number_of(c, &d->plan[k].expect) : NO_READING;
    for (int r = 0; r < u->nsrc; r++) {
        oyl_key a = changed ? as_key(&u->src[r], d->plan[k].expect, NULL) : (oyl_key){ 0 };
        x->after_src[r] = changed ? number_of(c, &a) : NO_READING;
    }
    return x;
}

/* Do the source's readers all read a and b as one key? */
static bool one_in_source(const upgrade *u, const key_nums *a, const key_nums *b) {
    for (int r = 0; r < u->nsrc; r++)
        if (a->src[r] == NO_READING || a->src[r] != b->src[r]) return false;
    return true;
}

/* Key k reads as number n, in this pass */
static void meet(clash_check *c, uint32_t n, uint32_t k) {
    if (n == NO_READING) return;
    read_num *e = &c->nums[n];
    if (e->pass != c->pass) {
        e->pass = c->pass;
        e->first = k;
        e->parted = false;
    } else if (e->first != k && !e->parted) {
        e->parted = !one_in_source(c->u, &c->by_node[e->first], &c->by_node[k]);
    }
}

/* Reader r reads a key as number n, and will as number to, in this pass */
static void follow(clash_check *c, int r, uint32_t n, uint32_t to) {
    if (n == NO_READING) return;
    read_num *e = &c->nums[n];
    if (e->from[r] != c->pass) {
        e->from[r] = c->pass;
        e->to[r] = to;
        e->split[r] = false;
    } else if (e->to[r] != to) {
        e->split[r] = true;
    }
}

/* Add the keys of mapping s, but for the << that merge, to the list */
static uint32_t add_keys(clash_check *c, const doc *d, uint32_t s, uint32_t n) {
    const oyl_tree *t = d->tree;
    const oyl_node *nodes = t->nodes;
    for (uint32_t pi = 0, p = s + 1; pi < nodes[s].len; pi++) {
        uint32_t pv = p + nodes[p].span, b = oyl_node_target(t, p);
        if (nodes[b].kind == OYL_NODE_SCALAR && d->plan[p].what != N_REMOVED &&
            !(oyl_tree_merge_key(t, p) && mergeable(t, s, pv)))
            c->list[n++] = b;
        p = pv + nodes[pv].span;
    }
    return n;
}

/* Report key k, if reader g reads it as one with another key only for
 * ignoring its tag (go-yaml v2) or comparing as Python does (PyYAML):
 * true if it does */
static bool report_joined(clash_check *c, doc *d, uint32_t k, int g) {
    upgrade *u = c->u;
    key_nums *x = &c->by_node[k];
    node_plan *pl = &d->plan[k];
    if (!x->folded[g]) return false;
    /* one left is reported already */
    if (x->joined || pl->what == N_REMOVED || (pl->what == N_SKIP && pl->told)) return true;
    x->joined = true;
    const char *as = x->folded[g] == 3 ? "its number, as Python compares keys (true, 1 and 1.0 are one, "
                                         "and a timestamp is its instant)"
                   : x->folded[g] == 2 ? "the bytes it decodes to, its tag aside"
                                       : "its text, its tag aside";
    if (pl->what == N_CHANGED) {
        undo_rewrite(u, d, k, keepf(u, "%s reads it as %s, so as another key of its mapping",
                                    u->src[g].name, as));
        return true;
    }
    const oyl_tree *t = d->tree;
    const oyl_node *n = &t->nodes[k];
    size_t tok = token_start(u, t->base + n->start, t->base + n->end);
    add_fix(u, OYL_FIX_SCALAR, tok, token_end(u, tok, t->base + n->end), (oyl_str){ NULL, 0 }, false,
            keepf(u, "%s reads this key as %s, so as another key of its mapping; "
                     "YAML 1.2 as two keys: left", u->src[g].name, as));
    pl->what = N_SKIP;
    pl->told = true;
    return true;
}

/* Report the keys of mapping m (the n in the list, written or merged) that
 * reader g reads as one and YAML 1.2 apart in the output: !foo x and x to
 * go-yaml v2, as it reads a key of a tag it doesn't resolve as its text and
 * a !!binary one as its bytes; 0.0 and false to PyYAML, as Python compares
 * them. No spelling keeps the tag or the type and joins them in YAML 1.2,
 * and a key set twice is the file's mistake. One pass, by the keys'
 * numbers. */
static void joined_keys(clash_check *c, doc *d, uint32_t n, int g) {
    upgrade *u = c->u;
    c->jpass++;
    for (uint32_t i = 0; i < n && !u->oom; i++) {
        uint32_t k = c->list[i];
        const key_nums *x = nums_of(c, d, k);
        uint32_t src = x->src[g], out = d->plan[k].what == N_CHANGED ? x->after : x->core;
        if (src == NO_READING || out == NO_READING) continue;
        read_num *e = &c->nums[src];
        if (e->jpass != c->jpass) {
            e->jpass = c->jpass;
            e->jout = out;
            e->jkey = k;
        } else if (e->jout != out && !report_joined(c, d, k, g)) {
            report_joined(c, d, e->jkey, g);
        }
    }
}

/* Undo the rewrites that would change how many keys mapping m has, written
 * in it or merged. Those joining keys the source has apart: `yes` and
 * `"yes"`, `on: 1` and `<<: {"on": 2}`, `<<: [{on: 1}, {"on": 2}]`, as one
 * would be lost, for every reader, and go-yaml v2's merge and YAML 1.2's
 * wouldn't agree on which. Those parting keys a reader has as one: `1` and
 * `0b1` to PyYAML, as it would change which value key 1 has. Every key merged
 * counts, those overridden on the way too: they're rewritten as well. A key
 * left has its readings back, so look again. */
/* Does mapping m merge one mapping and have no key of its own? Then it has
 * that one's keys, and that one's check is its own: that one, or NO_NODE */
#define NO_NODE UINT32_MAX
static uint32_t merges_one(const doc *d, uint32_t m) {
    const oyl_tree *t = d->tree;
    const oyl_node *nodes = t->nodes;
    uint32_t merged = 0, one = NO_NODE;
    for (uint32_t pi = 0, k = m + 1; pi < nodes[m].len; pi++) {
        uint32_t v = k + nodes[k].span, first;
        if (oyl_tree_merge_key(t, k) && mergeable(t, m, v)) {
            merged += merge_items(t, v, &first);
            one = oyl_node_target(t, first);
        } else if (d->plan[k].what != N_REMOVED) {
            return NO_NODE;
        }
        k = v + nodes[v].span;
    }
    return merged == 1 ? one : NO_NODE;
}

static void mapping_clashes(clash_check *c, doc *d, uint32_t m) {
    const oyl_tree *t = d->tree;
    upgrade *u = c->u;
    size_t at = t->base + t->nodes[m].start;
    if (merges_one(d, m) != NO_NODE) return;
    if (c->walk == UINT32_MAX) {
        memset(c->seen, 0, (t->len ? t->len : 1) * sizeof *c->seen);
        c->walk = 0;
    }
    uint32_t walk = ++c->walk, sp = 0;
    if (!spend(u, (uint64_t)t->nodes[m].len + 1, at)) return;
    push_merged(t, m, walk, c->seen, c->stack, &sp);
    uint32_t n = add_keys(c, d, m, 0);
    while (sp) {
        uint32_t s = c->stack[--sp];
        if (!spend(u, (uint64_t)t->nodes[s].len + 1, at)) return;
        push_merged(t, s, walk, c->seen, c->stack, &sp);
        n = add_keys(c, d, s, n);
    }
    bool again = false;
    for (uint32_t i = 0; i < n && !again; i++) again = d->plan[c->list[i]].what == N_CHANGED;
    while (again && !u->oom) {
        if (!spend(u, n, at)) return;
        again = false;
        c->pass++;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t k = c->list[i];
            const key_nums *x = nums_of(c, d, k);
            bool changed = d->plan[k].what == N_CHANGED;
            if (changed) {
                meet(c, x->after, k);
                for (int r = 0; r < u->nsrc; r++) meet(c, x->after_src[r], k);
            } else {
                for (int r = 0; r < u->nsrc; r++) meet(c, x->src[r], k);
                meet(c, x->core, k);
            }
            for (int r = 0; r < u->nsrc; r++) follow(c, r, x->src[r], changed ? x->after_src[r] : x->src[r]);
        }
        if (u->oom) return;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t k = c->list[i];
            if (d->plan[k].what != N_CHANGED) continue;
            const key_nums *x = &c->by_node[k];
            bool parted = c->nums[x->after].parted;
            for (int r = 0; r < u->nsrc; r++) parted |= c->nums[x->after_src[r]].parted;
            const char *why = parted ? "the rewrite would make two keys equal" : NULL;
            for (int r = 0; r < u->nsrc && !why; r++)
                if (c->nums[x->src[r]].split[r])
                    why = keepf(u, "%s reads it and another key as one", u->src[r].name);
            if (why) {
                undo_rewrite(u, d, k, why);
                again = true;
            }
        }
    }
    for (int r = 0; r < u->nsrc && !u->oom; r++)
        if (c->join[r] && spend(u, n, at)) joined_keys(c, d, n, r);
}

/* mapping_clashes for each mapping of a document */
static void key_clashes(upgrade *u, doc *d) {
    const oyl_tree *t = d->tree;
    size_t len = t->len ? t->len : 1;
    clash_check c = { .u = u, .hk = oyl_parser_hash_key(u->p) };
    /* joined_keys: for PyYAML's reader, and go-yaml v2's where a scalar is
     * tagged */
    bool tagged = false;
    for (uint32_t i = 0; i < t->len && !tagged; i++) {
        oyl_str tag = t->nodes[i].kind == OYL_NODE_SCALAR ? explicit_tag(t, i) : (oyl_str){ NULL, 0 };
        tagged = tag.len > 1 || (tag.len == 1 && tag.data[0] != '!');
    }
    for (int r = 0; r < u->nsrc; r++)
        c.join[r] = u->src[r].schema->tagged == OYL_TAGGED_PYYAML ||
                    (u->src[r].schema->tagged == OYL_TAGGED_GOYAML2 && tagged);
    c.by_node = calloc(len, sizeof *c.by_node);
    c.seen = calloc(len, sizeof *c.seen);
    c.stack = malloc(len * sizeof *c.stack);
    c.list = malloc(len * sizeof *c.list);
    if (!c.by_node || !c.seen || !c.stack || !c.list) {
        u->oom = true;
    } else {
        /* a rewrite undone gives its key its reading back, in each mapping
         * merging it, those checked before too: again, until none is */
        size_t undone;
        do {
            undone = u->nundone;
            for (uint32_t i = 0; i < t->len && !u->oom && !u->limit; i++)
                if (t->nodes[i].kind == OYL_NODE_MAPPING && d->plan[i].what != N_REMOVED)
                    mapping_clashes(&c, d, i);
        } while (u->nundone != undone && !u->oom && !u->limit);
    }
    free(c.nums);
    free(c.table);
    free(c.by_node);
    free(c.seen);
    free(c.stack);
    free(c.list);
}

/* ── Libyaml's leniencies, and %YAML 1.1 ─────────────────── */

/* \' in double-quoted scalar i, each at its backslash: count them, or
 * fix them when `fix` */
static size_t squote_escapes(upgrade *u, doc *d, uint32_t i, bool fix) {
    const oyl_tree *t = d->tree;
    const oyl_node *n = &t->nodes[i];
    size_t end = t->base + n->end, found = 0;
    size_t at = token_start(u, t->base + n->start, end);
    for (at++; at + 1 < end; at++) {
        if (u->in[at] != '\\') continue;
        if (u->in[at + 1] == '\'') {
            found++;
            if (fix && !covered(u, at, at + 1))
                add_fix(u, OYL_FIX_ESCAPE, at, at + 1, (oyl_str){ "", 0 }, true,
                        "\\' in double quotes, go-yaml v2's, is not a YAML 1.2 escape: "
                        "' alone reads the same");
        }
        at++;
    }
    return found;
}

/* The document a position is in: the last one starting before it */
static doc *doc_at(upgrade *u, size_t at) {
    size_t lo = 0, hi = u->ndocs;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (u->docs[mid].tree->base <= at) lo = mid + 1; else hi = mid;
    }
    return lo ? &u->docs[lo - 1] : NULL;
}

static bool holder(const oyl_node *n) {
    return (n->kind == OYL_NODE_SCALAR && (n->style == OYL_SCALAR_SINGLE_QUOTED ||
                                           n->style == OYL_SCALAR_DOUBLE_QUOTED)) ||
           ((n->kind == OYL_NODE_SEQUENCE || n->kind == OYL_NODE_MAPPING) && (n->flags & OYL_NODE_FLOW));
}

static size_t column_of(const upgrade *u, const oyl_tree *t, uint32_t i) {
    size_t s = t->base + t->nodes[i].start;
    return s - line_start(u, s);
}

/* Lines of quoted scalars or flow collections not indented past their
 * block (the warnings at `at`, in order): each indented one past the
 * column where the innermost such scalar or collection starts, and past
 * the outermost's: the inner one may start on a line this moved, the
 * outermost never does. One sweep of each document's nodes, the scalars
 * and collections that hold the line on a stack. */
static void indent_lines(upgrade *u, const size_t *at, size_t n) {
    uint32_t *stack = NULL;
    size_t sp = 0, scap = 0;
    doc *cur = NULL;
    uint32_t next = 0;
    for (size_t w = 0; w < n && !u->oom; w++) {
        size_t from = at[w];
        doc *d = doc_at(u, from);
        if (!d || d->left) continue;
        const oyl_tree *t = d->tree;
        if (d != cur) { cur = d; next = 0; sp = 0; }
        size_t c = from;
        while (c < u->len && oyl_is_blank((uint8_t)u->in[c])) c++;
        for (; next < t->len && t->base + t->nodes[next].start < from; next++) {
            if (!holder(&t->nodes[next])) continue;
            while (sp && t->base + t->nodes[stack[sp - 1]].end <= t->base + t->nodes[next].start) sp--;
            if (!grow((void **)&stack, &scap, sp + 1, sizeof *stack)) { u->oom = true; break; }
            stack[sp++] = next;
        }
        while (sp && t->base + t->nodes[stack[sp - 1]].end <= c) sp--;
        /* from - 1: a rewrite starting this line, as of 9_ at column 0,
         * doesn't take in the indentation added before it */
        if (!sp || u->oom || covered(u, from ? from - 1 : 0, c)) continue;
        size_t col = column_of(u, t, stack[sp - 1]), outer = column_of(u, t, stack[0]);
        if (outer > col) col = outer;
        u->slen = 0;
        for (size_t k = 0; k <= col; k++) sputs(u, " ");
        if (u->oom) break;
        add_fix(u, OYL_FIX_INDENT, from, c, keep(u, u->scratch, u->slen), true,
                "a line not indented past its block, or with a tab, which libyaml reads and YAML 1.2 "
                "doesn't: indented");
    }
    free(stack);
}

/* A block scalar ending the input without a line break: libyaml gives it
 * no final line feed, YAML 1.2 one. Its document, not left, and node; or
 * NULL */
static doc *chomped(upgrade *u, size_t at, uint32_t *node) {
    doc *d = doc_at(u, at);
    if (!d || d->left) return NULL;
    const oyl_tree *t = d->tree;
    for (uint32_t i = 0; i < t->len; i++) {
        const oyl_node *n = &t->nodes[i];
        if (n->kind == OYL_NODE_SCALAR && (n->style == OYL_SCALAR_LITERAL || n->style == OYL_SCALAR_FOLDED) &&
            token_start(u, t->base + n->start, t->base + n->end) == at) {
            *node = i;
            return d;
        }
    }
    return NULL;
}

/* As for any scalar, YAML 1.2's reading kept: a key's unless
 * KEYS_KEEP_VALUE, a value's if VALUES_KEEP_TEXT */
static bool chomp_keeps_text(const upgrade *u, const oyl_node *n) {
    return (n->flags & OYL_NODE_KEY) ? !(u->flags & OYL_UPGRADE_KEYS_KEEP_VALUE)
                                     : (u->flags & OYL_UPGRADE_VALUES_KEEP_TEXT) != 0;
}

/* YAML 1.2's reading, *c: the text and a line feed, as its tag takes them.
 * Given a line break at the end, does every reader read it so (1)? Or
 * does YAML 1.2 reject it, as !!int does "3\n" (0), or reader *who read
 * it otherwise, as *x (-1)? */
static int break_reads(upgrade *u, const doc *d, uint32_t i, reading *c, reading *x, int *who) {
    const oyl_tree *t = d->tree;
    oyl_str text = oyl_node_text(t, i), own = explicit_tag(t, i);
    oyl_scalar_style style = (oyl_scalar_style)t->nodes[i].style;
    u->slen = 0;
    sput(u, text.data, text.len);
    sputs(u, "\n");
    oyl_str with = keep(u, u->scratch, u->slen);
    if (u->oom) return 0;
    *c = read_as(u, &u->core, with, style, own);
    if (!c->ok) return 0;
    for (int r = 0; r < u->nsrc; r++) {
        *x = read_as(u, &u->src[r], with, style, own);
        if (!same(x, c)) {
            *who = r;
            return -1;
        }
    }
    return 1;
}

/* YAML 1.2's reading, c: a line break at the end, for every reader */
static void chomp_break(upgrade *u, doc *d, uint32_t i, const reading *c) {
    if (!add_fix(u, OYL_FIX_CHOMP, u->len, u->len, keep(u, "\n", 1), true,
                 "a block scalar ending the input without a line break: libyaml gives it no final "
                 "line feed, YAML 1.2 one; a line break added, YAML 1.2's reading kept"))
        return;
    if (d->plan[i].what == N_SAME || d->plan[i].what == N_CHANGED) {
        d->plan[i].what = N_CHANGED;
        d->plan[i].fix = u->nfixes;
        d->plan[i].expect = c->key;
    }
}

/* Given a line break, reader `who` would read it otherwise, as x: left.
 * One left already is reported already, or errs in the source. */
static void chomp_left(upgrade *u, doc *d, uint32_t i, size_t at, const reading *c, const reading *x,
                       int who) {
    if (d->plan[i].what != N_SAME) return;
    char b1[64], b2[64];
    size_t end = token_end(u, at, d->tree->base + d->tree->nodes[i].end);
    if (!add_fix(u, OYL_FIX_CHOMP, at, end, (oyl_str){ NULL, 0 }, false,
                 keepf(u, "a block scalar ending the input without a line break: libyaml gives it no "
                          "final line feed, YAML 1.2 one; given a line break, %s would read %s, YAML 1.2 "
                          "%s: left", u->src[who].name, describe(u, x, b1, sizeof b1),
                       describe(u, c, b2, sizeof b2))))
        return;
    d->plan[i].what = N_SKIP;
}

/* Such a key, its text kept, is decided with the scalars: given a line
 * break, it reads otherwise to the source, and may become another key's
 * equal, or part from one (key_clashes). Rewritten, removed or left, it
 * stays as it is. */
static void chomp_key(upgrade *u, doc *d) {
    /* one block scalar ends the input: in the last document, if any */
    uint32_t i;
    if (u->eof_at == SIZE_MAX || d != &u->docs[u->ndocs - 1] || chomped(u, u->eof_at, &i) != d) return;
    const oyl_node *n = &d->tree->nodes[i];
    if (!(n->flags & OYL_NODE_KEY) || !chomp_keeps_text(u, n) || d->plan[i].what != N_SAME) return;
    reading c = { 0 }, x = { 0 };
    int who = 0, r = break_reads(u, d, i, &c, &x, &who);
    if (u->oom) return;
    if (r > 0) chomp_break(u, d, i, &c);
    else if (r < 0) chomp_left(u, d, i, u->eof_at, &c, &x, who);
    /* YAML 1.2 rejecting it: stripped (chomp), its value kept */
}

static void chomp(upgrade *u, size_t at) {
    uint32_t i;
    doc *d = chomped(u, at, &i);
    if (!d || covered(u, at, at + 1)) return;
    const oyl_node *n = &d->tree->nodes[i];
    oyl_str text = oyl_node_text(d->tree, i);
    /* YAML 1.2's reading kept, if every reader can read it so; a key's
     * decided by chomp_key. One YAML 1.2 rejects keeps its value, as any
     * scalar does. */
    const char *rejects = "";
    if (chomp_keeps_text(u, n)) {
        reading c = { 0 }, x = { 0 };
        int who = 0, r = break_reads(u, d, i, &c, &x, &who);
        if (u->oom) return;
        if (r != 0) {
            if (n->flags & OYL_NODE_KEY) return;
            if (r > 0) chomp_break(u, d, i, &c);
            else chomp_left(u, d, i, at, &c, &x, who);
            return;
        }
        rejects = ", which its tag rejects";
    }
    /* the value kept: when it ends with a line feed, the last line was an
     * empty one (after |+, keeping the line feeds before it): removed; else
     * | becomes |-, |+ |- */
    size_t ls = line_start(u, u->len);
    if (text.len && text.data[text.len - 1] == '\n' && ls > at && ls < u->len) {
        add_fix(u, OYL_FIX_CHOMP, ls, u->len, (oyl_str){ "", 0 }, true,
                keepf(u, "a block scalar ending the input with an empty line without a line break: "
                         "libyaml gives it no line feed, YAML 1.2 one%s; removed, the value kept", rejects));
        return;
    }
    const char *why = keepf(u, "a block scalar ending the input without a line break: libyaml gives it no "
                               "final line feed, YAML 1.2 one%s; stripped, the value kept", rejects);
    size_t h = at + 1;
    for (int i = 0; i < 2 && h < u->len; i++, h++)
        if (u->in[h] == '+') {
            add_fix(u, OYL_FIX_CHOMP, h, h + 1, keep(u, "-", 1), true, why);
            return;
        } else if (!(u->in[h] >= '1' && u->in[h] <= '9')) {
            break;
        }
    add_fix(u, OYL_FIX_CHOMP, at + 1, at + 1, keep(u, "-", 1), true, why);
}

/* %YAML 1.1 before document k: removed, with its line */
static void directive(upgrade *u, size_t k) {
    const oyl_tree *t = u->docs[k].tree;
    int major, minor;
    if (!oyl_tree_yaml_version(t, &major, &minor) || major != 1 || minor != 1) return;
    size_t at = k ? u->docs[k - 1].tree->base : text_start(u), found = SIZE_MAX;
    if (line_start(u, at) != at) at = past_break(u, line_end(u, at));
    while (at < t->base) {   /* the last %YAML line before the document */
        if (at + 5 < u->len && memcmp(u->in + at, "%YAML", 5) == 0 && oyl_is_blank((uint8_t)u->in[at + 5]))
            found = at;
        size_t e = line_end(u, at);
        if (e >= u->len) break;
        at = past_break(u, e);
    }
    if (found == SIZE_MAX) return;
    add_fix(u, OYL_FIX_DIRECTIVE, found, past_break(u, line_end(u, found)), (oyl_str){ "", 0 }, true,
            "%YAML 1.1 removed: a YAML 1.2 reader would read the document as 1.1, and go-yaml v2 "
            "rejects %YAML 1.2; without it each reads its own version, alike");
}

/* ── Checking the output ─────────────────────────────────── */

static oyl_status fail(upgrade *u, size_t at, const char *msg) {
    oyl_parser_fail(u->p, OYL_ERR_PARSE, mark_at(u, at), msg);
    return OYL_ERR_PARSE;
}

/* Merges too costly to work out or check: OYL_ERR_LIMIT, as the tree's */
static oyl_status too_costly(upgrade *u, size_t at) {
    oyl_parser_fail(u->p, OYL_ERR_LIMIT, mark_at(u, at),
                    "the merges are too costly for oyl_upgrade to check");
    return OYL_ERR_LIMIT;
}

/* The output, read by dialect `dl` (reader `r`), against the plans: each
 * document's trees in `trees` */
/* Does reader r's tree compare timestamp keys otherwise than r? PyYAML's
 * compares them by their instant, as Python does datetimes; a PyYAML that
 * hands programs a timestamp as its text compares that text, so its trees
 * must too (oyl_parser_set_ts_text_keys). go-yaml v2's trees already do. */
static bool ts_text_keys(const reader *r) {
    return r->ts_text && r->schema->tagged == OYL_TAGGED_PYYAML;
}

static oyl_status check_one(upgrade *u, oyl_str out, const oyl_dialect *dl, const reader *r,
                            oyl_arena *a, oyl_tree **trees) {
    oyl_parser *q = oyl_parser_new(out.data, out.len, a);
    if (!q) return OYL_ERR_MEMORY;
    oyl_parser_copy_limits(q, u->p);
    oyl_parser_set_dialect(q, dl);
    oyl_parser_set_ts_text_keys(q, ts_text_keys(r));
    for (size_t k = 0; k <= u->ndocs; k++) {
        oyl_tree *ot = NULL;
        oyl_status st = oyl_parse_tree(q, &ot);
        if (st == OYL_ERR_MEMORY) { oyl_parser_free(q); return st; }
        if (st != OYL_OK || (k < u->ndocs) != (ot != NULL)) {
            char msg[384];
            snprintf(msg, sizeof msg, "oyl_upgrade's output doesn't read as %s: %s (a bug in "
                     "oyl_upgrade)", r->name, st != OYL_OK ? oyl_parser_error(q) : "documents differ");
            oyl_tree_free(ot);
            oyl_parser_free(q);
            return fail(u, k < u->ndocs ? u->docs[k].tree->base : u->len, msg);
        }
        if (k == u->ndocs) break;
        trees[k] = ot;
        doc *d = &u->docs[k];
        const oyl_tree *it = d->tree;
        uint32_t j = 0;
        for (uint32_t i = 0; i < it->len; i++) {
            if (!d->left && d->plan[i].what == N_REMOVED) continue;
            if (j >= ot->len || ot->nodes[j].kind != it->nodes[i].kind) {
                oyl_parser_free(q);
                return fail(u, it->base + it->nodes[i].start,
                            "oyl_upgrade's output has another structure (a bug in oyl_upgrade)");
            }
            const node_plan *pl = &d->plan[i];
            if (!d->left && it->nodes[i].kind == OYL_NODE_SCALAR &&
                (pl->what == N_SAME || pl->what == N_CHANGED)) {
                reading x = read_as(u, r, oyl_node_text(ot, j), (oyl_scalar_style)ot->nodes[j].style,
                                    explicit_tag(ot, j));
                reading want = { .ok = true, .key = pl->expect };
                if (!same(&x, &want)) {
                    char msg[384], b1[64], b2[64];
                    snprintf(msg, sizeof msg, "after oyl_upgrade %s reads %s here, not %s (a bug in "
                             "oyl_upgrade)", r->name, describe(u, &x, b1, sizeof b1),
                             describe(u, &want, b2, sizeof b2));
                    oyl_parser_free(q);
                    return fail(u, it->base + it->nodes[i].start, msg);
                }
            }
            j++;
        }
        if (j != ot->len) {
            oyl_parser_free(q);
            return fail(u, it->base, "oyl_upgrade's output has another structure (a bug in oyl_upgrade)");
        }
    }
    oyl_parser_free(q);
    return OYL_OK;
}

/* Mapping m, not yet left: is it? Yes if a key of it was left, or it merges
 * a mapping left: it reads as that one does, which is reported there. */
static void left_too(doc *d, uint32_t m) {
    const oyl_tree *t = d->tree;
    const oyl_node *nodes = t->nodes;
    if (d->plan[m].what != N_SAME) return;
    uint32_t k = m + 1;
    for (uint32_t pi = 0; pi < nodes[m].len; pi++) {
        uint32_t v = k + nodes[k].span;
        if (oyl_tree_merge_key(t, k) && mergeable(t, m, v)) {
            uint32_t c, count = merge_items(t, v, &c);
            for (uint32_t i = 0; i < count; i++, c += nodes[c].span)
                if (d->plan[oyl_node_target(t, c)].what == N_SKIP) d->plan[m].what = N_SKIP;
        } else if (d->plan[oyl_node_target(t, k)].what == N_SKIP) {
            d->plan[m].what = N_SKIP;
        }
        k = v + nodes[v].span;
    }
}

/* What a mapping merges ends before it does (trees see to that), so going
 * through them by where they end sees each left before what merges it */
static oyl_status spread_left(doc *d) {
    const oyl_tree *t = d->tree;
    uint32_t *open = malloc((t->len ? t->len : 1) * sizeof *open), sp = 0;
    if (!open) return OYL_ERR_MEMORY;
    for (uint32_t i = 0; i <= t->len; i++) {
        while (sp && i >= open[sp - 1] + t->nodes[open[sp - 1]].span) left_too(d, open[--sp]);
        if (i < t->len && t->nodes[i].kind == OYL_NODE_MAPPING) open[sp++] = i;
    }
    free(open);
    return OYL_OK;
}

/* Every mapping that merges as a program reads it: nothing commented out
 * that go-yaml v2 reads, and, unless reported, alike in each tree. Those
 * that merge one mapping and have no keys of their own all have its keys:
 * the first of them for each is checked (`once`). */
static oyl_status check_merges_in(upgrade *u, doc *d, size_t k, oyl_tree **trees[], int n, uint8_t *once) {
    /* output node j's input node, for the mappings whose merges disagree */
    const oyl_tree *it = d->tree;
    uint32_t j = 0;
    for (uint32_t i = 0; i < it->len; i++) {
        if (d->plan[i].what == N_REMOVED) continue;
        bool merging = false;
        if (it->nodes[i].kind == OYL_NODE_MAPPING) {
            uint32_t c = i + 1;
            for (uint32_t pi = 0; pi < it->nodes[i].len; pi++) {
                if (oyl_tree_merge_key(it, c)) merging = true;
                c += it->nodes[c].span;
                c += it->nodes[c].span;
            }
        }
        uint32_t one = merging ? merges_one(d, i) : NO_NODE;
        if (one != NO_NODE) {
            if (once[one]) merging = false;
            once[one] = 1;
        }
        const oyl_pair *p0, *pr;
        size_t n0, nr;
        size_t at = it->base + it->nodes[i].start;
        oyl_arena *a = u->tmp;   /* the entries, for this mapping only */
        oyl_arena_reset(a);
        if (merging && it->merge == OYL_MERGE_ORDERED) {
            oyl_status st = oyl_node_entries(it, i, 0, a, &p0, &n0);
            if (st == OYL_ERR_LIMIT) return too_costly(u, at);
            if (st == OYL_ERR_MEMORY) return st;
            for (size_t e = 0; st == OYL_OK && e < n0; e++)
                if (d->plan[p0[e].key].what == N_REMOVED || d->plan[p0[e].value].what == N_REMOVED)
                    return fail(u, at, "oyl_upgrade commented out a key go-yaml v2 reads (a bug in oyl_upgrade)");
        }
        if (merging && d->plan[i].what != N_SKIP) {
            oyl_status st = oyl_node_entries(trees[0][k], j, 0, a, &p0, &n0);
            if (st == OYL_ERR_LIMIT) return too_costly(u, at);
            if (st == OYL_ERR_MEMORY) return st;
            for (int r = 1; r < n && st == OYL_OK; r++) {
                oyl_status sr = oyl_node_entries(trees[r][k], j, 0, a, &pr, &nr);
                if (sr == OYL_ERR_LIMIT) return too_costly(u, at);
                if (sr == OYL_ERR_MEMORY) return sr;
                if (sr != OYL_OK || nr != n0 || memcmp(pr, p0, n0 * sizeof *p0) != 0)
                    return fail(u, at, "after oyl_upgrade the readers merge this mapping otherwise "
                                       "(a bug in oyl_upgrade)");
            }
        }
        j++;
    }
    return OYL_OK;
}

static oyl_status check_merges(upgrade *u, oyl_tree **trees[], int n) {
    for (size_t k = 0; k < u->ndocs; k++) {
        doc *d = &u->docs[k];
        if (d->left) continue;
        oyl_status st = spread_left(d);
        if (st != OYL_OK) return st;
        uint8_t *once = calloc(d->tree->len ? d->tree->len : 1, 1);
        if (!once) return OYL_ERR_MEMORY;
        st = check_merges_in(u, d, k, trees, n, once);
        free(once);
        if (st != OYL_OK) return st;
    }
    return OYL_OK;
}

/* The keys of a tree that a reader reads as ints beyond 64 bits, each
 * numbered by its value (oyl_schema_big_int): a tree tells them apart by
 * their text (oyl_node_entries), the upgrade by their value, as the
 * readers do. Worked out once for each key, so that a mapping merged into
 * many costs no more than its keys */
typedef struct {
    uint32_t *num;     /* by node: its number, 0 for none (or one too long to compare) */
    uint64_t *seen;    /* by number: the last count that met it */
    uint64_t  pass;
} big_keys;

typedef struct {
    oyl_str  value;
    uint32_t node;
} big_key;

static int by_value(const void *x, const void *y) {
    return oyl_bytes_cmp(((const big_key *)x)->value, ((const big_key *)y)->value);
}

static void big_keys_free(big_keys *b) {
    free(b->num);
    free(b->seen);
}

static oyl_status number_big_keys(upgrade *u, const reader *r, const oyl_tree *t, big_keys *b) {
    *b = (big_keys){ 0 };
    big_key *at = NULL;
    size_t n = 0, cap = 0;
    uint32_t nums = 0;
    oyl_arena *a = oyl_arena_new(4096);
    b->num = calloc(t->len ? t->len : 1, sizeof *b->num);
    if (!a || !b->num) u->oom = true;
    for (uint32_t i = 0; i < t->len && !u->oom; i++) {
        if (!(t->nodes[i].flags & OYL_NODE_KEY)) continue;
        uint32_t k = oyl_node_target(t, i);   /* an alias: its node, read once */
        if (t->nodes[k].kind != OYL_NODE_SCALAR || b->num[k]) continue;
        b->num[k] = UINT32_MAX;
        reading x = read_in(u, r, oyl_node_text(t, k), (oyl_scalar_style)t->nodes[k].style,
                            explicit_tag(t, k), a);
        if (u->oom || !x.ok || x.vague || x.key.value.kind != OYL_VALUE_STR ||
            !oyl_key_tag_eq(x.key.tag, OYL_TAG_INT))
            continue;
        if (!grow((void **)&at, &cap, n + 1, sizeof *at)) u->oom = true;
        else at[n++] = (big_key){ x.key.value.as.s, k };
    }
    if (!u->oom && n > 1) {
        qsort(at, n, sizeof *at, by_value);
        for (size_t i = 0; i < n; i++) {
            if (!i || oyl_bytes_cmp(at[i - 1].value, at[i].value) != 0) nums++;
            b->num[at[i].node] = nums;
        }
        if (!(b->seen = calloc((size_t)nums + 1, sizeof *b->seen))) u->oom = true;
    }
    free(at);
    if (a) oyl_arena_free(a);
    if (!u->oom && (!nums || nums == n)) {   /* no two alike: nothing to count once */
        big_keys_free(b);
        *b = (big_keys){ 0 };
    } else if (!u->oom) {
        for (uint32_t i = 0; i < t->len; i++)
            if (b->num[i] == UINT32_MAX) b->num[i] = 0;
    }
    return u->oom ? OYL_ERR_MEMORY : OYL_OK;
}

/* How many keys mapping m has to the reader that numbered b, merges
 * applied, those it reads as one int beyond 64 bits counted once: a key
 * written twice, 0017 and 017 beyond 64 bits, stays one when both are
 * rewritten to one text, as within 64 bits (ClusterFuzzLite). *st if the
 * tree can't say (past its bound, OYL_ERR_LIMIT) or memory runs out */
static size_t key_count(upgrade *u, const oyl_tree *t, big_keys *b, uint32_t m, oyl_status *st) {
    const oyl_pair *pairs;
    size_t n, again = 0;
    oyl_arena_reset(u->tmp);
    oyl_status s = oyl_node_entries(t, m, 0, u->tmp, &pairs, &n);
    if (s != OYL_OK) {
        if (*st == OYL_OK) *st = s;
        return 0;
    }
    b->pass++;
    for (size_t i = 0; i < n && b->num; i++) {
        uint32_t k = b->num[oyl_node_target(t, pairs[i].key)];
        if (!k) continue;
        if (b->seen[k] == b->pass) again++;
        else b->seen[k] = b->pass;
    }
    return n - again;
}

/* Does each reader of the source see as many keys in each mapping as before?
 * Each reader's trees of the input are `in`, the first reader's being the
 * documents' own */
static oyl_status check_key_counts(upgrade *u, oyl_tree **trees[], oyl_tree **in[]) {
    for (size_t k = 0; k < u->ndocs; k++) {
        doc *d = &u->docs[k];
        if (d->left) continue;
        const oyl_tree *it = d->tree;
        for (int r = 0; r < u->nsrc; r++) {
            const oyl_tree *ir = in[r] ? in[r][k] : it;
            big_keys bi, bo;
            oyl_status st = number_big_keys(u, &u->src[r], ir, &bi);
            if (st == OYL_OK) st = number_big_keys(u, &u->src[r], trees[r][k], &bo);
            else bo = (big_keys){ 0 };
            uint32_t j = 0;
            for (uint32_t i = 0; i < it->len && st == OYL_OK; i++) {
                if (d->plan[i].what == N_REMOVED) continue;
                /* one that merges one mapping and has no keys of its own has
                 * as many as that one, counted on its own */
                if (it->nodes[i].kind == OYL_NODE_MAPPING && merges_one(d, i) == NO_NODE) {
                    size_t before = key_count(u, ir, &bi, i, &st), after = key_count(u, trees[r][k], &bo, j, &st);
                    if (st == OYL_ERR_LIMIT) st = too_costly(u, it->base + it->nodes[i].start);
                    else if (st == OYL_OK && before != after)
                        st = fail(u, it->base + it->nodes[i].start,
                                  "after oyl_upgrade a reader sees another number of keys here "
                                  "(a bug in oyl_upgrade)");
                }
                j++;
            }
            big_keys_free(&bi);
            big_keys_free(&bo);
            if (st != OYL_OK) return st;
        }
    }
    return OYL_OK;
}

/* The input's documents, as dialect dl reads them for reader r */
static oyl_status read_input(upgrade *u, const oyl_dialect *dl, const reader *r, oyl_arena *a,
                             oyl_tree **trees) {
    oyl_parser *q = oyl_parser_new(u->in, u->len, a);
    if (!q) return OYL_ERR_MEMORY;
    oyl_parser_copy_limits(q, u->p);
    oyl_parser_set_dialect(q, dl);
    oyl_parser_set_ts_text_keys(q, ts_text_keys(r));
    oyl_status st = OYL_OK;
    for (size_t k = 0; k < u->ndocs && st == OYL_OK; k++) st = oyl_parse_tree(q, &trees[k]);
    oyl_parser_free(q);
    return st;
}

static oyl_status check(upgrade *u, oyl_str out) {
    int n = u->nsrc + 1;
    oyl_tree **trees[3] = { NULL, NULL, NULL }, **in[2] = { NULL, NULL };
    oyl_arena *a = oyl_arena_new(4096);
    oyl_status st = a ? OYL_OK : OYL_ERR_MEMORY;
    for (int r = 0; r < n && st == OYL_OK; r++) {
        trees[r] = calloc(u->ndocs ? u->ndocs : 1, sizeof *trees[r]);
        if (!trees[r]) { st = OYL_ERR_MEMORY; break; }
        const reader *rd = r < u->nsrc ? &u->src[r] : &u->core;
        st = check_one(u, out, r < u->nsrc ? u->check[r] : oyl_dialect_yaml12(), rd, a, trees[r]);
    }
    if (st == OYL_OK) st = check_merges(u, trees, n);
    /* the input as the readers read it: the first's is the document's own
     * tree, unless its timestamp keys compare otherwise (ts_text_keys);
     * go-yaml v2's read already (go_in) */
    for (int r = 0; r < u->nsrc && st == OYL_OK; r++) {
        if (r == 0 && !ts_text_keys(&u->src[0])) continue;
        if (r == 1 && u->go_in) {
            in[1] = u->go_in;
            continue;
        }
        in[r] = calloc(u->ndocs ? u->ndocs : 1, sizeof *in[r]);
        st = in[r] ? read_input(u, u->check[r], &u->src[r], a, in[r]) : OYL_ERR_MEMORY;
    }
    /* a reader of the input or output whose merges are too costly to work
     * out can't be checked: as the source's (run) */
    for (size_t k = 0; k < u->ndocs && st == OYL_OK; k++)
        for (int r = 0; r < n + 2 && st == OYL_OK; r++) {
            const oyl_tree *t = r < n ? trees[r][k] : in[r - n] ? in[r - n][k] : NULL;
            if (t && t->merges_costly) st = too_costly(u, u->docs[k].tree->base);
        }
    if (st == OYL_OK) st = check_key_counts(u, trees, in);
    for (int r = 0; r < n; r++) {
        if (!trees[r]) continue;
        for (size_t k = 0; k < u->ndocs; k++) oyl_tree_free(trees[r][k]);
        free(trees[r]);
    }
    for (int r = 0; r < 2; r++) {
        if (!in[r] || in[r] == u->go_in) continue;
        for (size_t k = 0; k < u->ndocs; k++) oyl_tree_free(in[r][k]);
        free(in[r]);
    }
    oyl_arena_free(a);
    return st;
}

/* ── The upgrade ─────────────────────────────────────────── */

static int by_start(const void *x, const void *y) {
    const fix_rec *a = x, *b = y;
    if (a->start != b->start) return a->start < b->start ? -1 : 1;
    return (a->end > b->end) - (a->end < b->end);
}

static const char *dialect_name(const oyl_dialect *d) {
    return d == oyl_dialect_yaml11() ? "PyYAML" : d == oyl_dialect_goyaml2() ? "go-yaml v2" : "the source";
}

/* Read every document with p */
static oyl_status read_docs(upgrade *u, oyl_parser *p) {
    for (;;) {
        oyl_tree *t = NULL;
        oyl_status st = oyl_parse_tree(p, &t);
        if (u->oom) { oyl_tree_free(t); return OYL_ERR_MEMORY; }
        if (st != OYL_OK) return st;
        if (!t) return OYL_OK;
        if (!grow((void **)&u->docs, &u->docs_cap, u->ndocs + 1, sizeof *u->docs)) {
            oyl_tree_free(t);
            return OYL_ERR_MEMORY;
        }
        doc *d = &u->docs[u->ndocs++];
        d->tree = t;
        d->plan = calloc(t->len ? t->len : 1, sizeof *d->plan);
        if (!d->plan) return OYL_ERR_MEMORY;
        int dmaj, dmin;
        oyl_dialect_version(oyl_tree_dialect(t), &dmaj, &dmin);
        d->left = dmin != 1;
    }
}

/* A \' made the reader go-yaml v2: read the input again as it does, so that
 * the trees have its keys and its merges, as when the caller names it */
static oyl_status read_as_goyaml2(upgrade *u) {
    for (size_t k = 0; k < u->ndocs; k++) {
        oyl_tree_free(u->docs[k].tree);
        free(u->docs[k].plan);
    }
    u->ndocs = 0;
    u->nheard = 0;
    oyl_parser *q = oyl_parser_new(u->in, u->len, u->arena);
    if (!q) return OYL_ERR_MEMORY;
    oyl_parser_copy_limits(q, u->p);
    oyl_parser_set_dialect(q, oyl_dialect_goyaml2());
    oyl_parser_set_warn(q, hear, u);
    u->rereading = true;
    oyl_status st = read_docs(u, q);
    if (st != OYL_OK && st != OYL_ERR_MEMORY) {
        char msg[384];
        snprintf(msg, sizeof msg, "neither PyYAML nor go-yaml v2 reads this file: \\' in double quotes "
                 "is an error to PyYAML, and to go-yaml v2 %s", oyl_parser_error(q));
        oyl_parser_fail(u->p, st, oyl_parser_error_mark(q), msg);
    }
    oyl_parser_free(q);
    return st;
}

static oyl_status run(upgrade *u, oyl_str *out) {
    oyl_parser *p = u->p;
    const oyl_dialect *dl = oyl_parser_default_dialect(p);
    int major, minor;
    oyl_dialect_version(dl, &major, &minor);
    bool unknown = minor != 1;
    u->core = (reader){ oyl_schema_core(), false, "YAML 1.2" };
    if (unknown) {
        /* read with both 1.1 readers' leniencies; each one's types below */
        const oyl_dialect *both = oyl_dialect_new(u->arena, "1.1", oyl_schema_yaml11(),
                                                  OYL_SYNTAX_SQUOTE_ESCAPE | OYL_SYNTAX_EOF_NO_BREAK |
                                                  OYL_SYNTAX_FLOW_INDENT, OYL_MERGE_YAML);
        if (!both) return OYL_ERR_MEMORY;
        oyl_parser_set_dialect(p, both);
    } else {
        const oyl_schema *sc = oyl_dialect_schema(dl);
        u->src[0] = (reader){ sc, (u->flags & OYL_UPGRADE_TIMESTAMPS_TEXT) || dl == oyl_dialect_goyaml2() ||
                                  sc == oyl_schema_goyaml2(), dialect_name(dl) };
        u->nsrc = 1;
        u->check[0] = dl;
        u->ordered = oyl_dialect_merge(dl) == OYL_MERGE_ORDERED;
    }

    oyl_status read = read_docs(u, p);
    if (read != OYL_OK) return read;

    /* lines, for marks */
    u->nlines = 1;
    for (size_t i = 0; i < u->len; i++)
        if (u->in[i] == '\n' || (u->in[i] == '\r' && (i + 1 >= u->len || u->in[i + 1] != '\n'))) u->nlines++;
    u->lines = malloc(u->nlines * sizeof *u->lines);
    if (!u->lines) return OYL_ERR_MEMORY;
    u->lines[0] = text_start(u);
    for (size_t i = 0, l = 1; i < u->len; i++)
        if (u->in[i] == '\n' || (u->in[i] == '\r' && (i + 1 >= u->len || u->in[i + 1] != '\n')))
            u->lines[l++] = i + 1;

    /* the reader unknown: what the file rules out */
    if (unknown) {
        bool has12 = false;
        size_t sq = 0, sq_at = 0;
        for (size_t k = 0; k < u->ndocs; k++) {
            doc *d = &u->docs[k];
            if (d->left) { has12 = true; continue; }
            for (uint32_t i = 0; i < d->tree->len; i++)
                if (d->tree->nodes[i].kind == OYL_NODE_SCALAR &&
                    d->tree->nodes[i].style == OYL_SCALAR_DOUBLE_QUOTED && !sq &&
                    (sq = squote_escapes(u, d, i, false)) != 0)
                    sq_at = d->tree->base + d->tree->nodes[i].start;
        }
        reader py = { oyl_schema_yaml11(), (u->flags & OYL_UPGRADE_TIMESTAMPS_TEXT) != 0, "PyYAML" };
        reader go = { oyl_schema_goyaml2(), true, "go-yaml v2" };
        if (sq && has12)
            return fail(u, sq_at, "neither PyYAML nor go-yaml v2 reads this file: \\' in double quotes "
                                  "is an error to PyYAML, %YAML 1.2 to go-yaml v2");
        if (sq) {
            oyl_status st = read_as_goyaml2(u);
            if (st != OYL_OK) return st;
            u->src[0] = go;
            u->check[0] = oyl_dialect_goyaml2();
            u->nsrc = 1;
            u->ordered = true;
        } else if (has12) {
            u->src[0] = py;
            u->check[0] = oyl_dialect_yaml11();
            u->nsrc = 1;
        } else {
            u->src[0] = py;
            u->src[1] = go;
            u->check[0] = oyl_dialect_yaml11();
            u->check[1] = oyl_dialect_goyaml2();
            u->nsrc = 2;
            u->merge_disagree = true;
        }
    }
    /* readers that merge otherwise: go-yaml v2's tree says which keys a <<
     * overrides to it (merges); one it can't read is checked below, and
     * merges too costly to work out are refused below */
    bool costly = false;
    for (size_t k = 0; k < u->ndocs; k++) costly |= !u->docs[k].left && u->docs[k].tree->merges_costly;
    if (u->merge_disagree && !costly) {
        u->go_arena = oyl_arena_new(4096);
        u->go_in = u->go_arena ? calloc(u->ndocs ? u->ndocs : 1, sizeof *u->go_in) : NULL;
        if (!u->go_in) return OYL_ERR_MEMORY;
        oyl_status st = read_input(u, u->check[1], &u->src[1], u->go_arena, u->go_in);
        if (st == OYL_ERR_MEMORY) return st;
        if (st != OYL_OK) {
            for (size_t k = 0; k < u->ndocs; k++) oyl_tree_free(u->go_in[k]);
            free(u->go_in);
            u->go_in = NULL;
        }
    }

    /* decide: merges first, as what they comment out needs nothing else;
     * then scalars, and keys made equal */
    u->eof_at = SIZE_MAX;
    for (size_t h = 0; h < u->nheard; h++)
        if (u->heard[h].msg == oyl_msg_eof_no_break) u->eof_at = u->heard[h].offset;
    odd_breaks(u);
    for (size_t k = 0; k < u->ndocs && !u->oom && !u->limit; k++) {
        doc *d = &u->docs[k];
        const oyl_tree *t = d->tree;
        if (d->left) continue;
        /* merges the tree couldn't work out can't be checked */
        if (t->merges_costly) {
            spend(u, UINT64_MAX, t->base);
            break;
        }
        /* the tree's, times 16: a few passes over each mapping's keys, merged
         * as the tree has them, for each reader, and again for keys undone */
        u->budget = ((uint64_t)t->len * 16 + 100000) * 64;
        free(u->mhashed);
        u->mhashed = calloc(t->len ? t->len : 1, 1);
        if (!u->mhashed) return OYL_ERR_MEMORY;
        if (u->mkeys) memset(u->mkeys, 0xff, u->mkeys_cap * sizeof *u->mkeys);
        u->mkeys_len = 0;
        if (u->ordered || u->merge_disagree)
            for (uint32_t i = 0; i < t->len && !u->oom && !u->limit; i++)
                if (t->nodes[i].kind == OYL_NODE_MAPPING && d->plan[i].what != N_REMOVED)
                    merges(u, d, i);
        for (uint32_t i = 0; i < t->len && !u->oom && !u->limit; i++)
            if (t->nodes[i].kind == OYL_NODE_SCALAR && d->plan[i].what != N_REMOVED)
                decide(u, d, i);
        chomp_key(u, d);
        if (!u->limit) key_clashes(u, d);
    }
    if (u->oom) return OYL_ERR_MEMORY;
    if (u->limit) return too_costly(u, u->limit_at);
    /* the rest, outside what those replaced */
    note_cover(u);
    for (size_t k = 0; k < u->ndocs && !u->oom; k++) {
        doc *d = &u->docs[k];
        if (d->left) continue;
        for (uint32_t i = 0; i < d->tree->len; i++)
            if (d->tree->nodes[i].kind == OYL_NODE_SCALAR && d->plan[i].what != N_REMOVED &&
                d->plan[i].what != N_CHANGED && d->tree->nodes[i].style == OYL_SCALAR_DOUBLE_QUOTED)
                squote_escapes(u, d, i, true);
        directive(u, k);
    }
    size_t *ats = malloc((u->nheard ? u->nheard : 1) * sizeof *ats), nl = 0;
    if (!ats) return OYL_ERR_MEMORY;
    for (size_t h = 0; h < u->nheard && !u->oom; h++) {
        if (u->heard[h].msg == oyl_msg_flow_indent) ats[nl++] = u->heard[h].offset;
        else chomp(u, u->heard[h].offset);
    }
    if (nl) qsort(ats, nl, sizeof *ats, by_offset);
    indent_lines(u, ats, nl);
    free(ats);
    if (u->oom) return OYL_ERR_MEMORY;

    /* the output */
    if (u->nfixes) qsort(u->fixes, u->nfixes, sizeof *u->fixes, by_start);
    size_t total = u->len, last = 0;
    for (size_t f = 0; f < u->nfixes; f++) {
        fix_rec *r = &u->fixes[f];
        if (!r->fix.fixed) continue;
        if (r->start < last)
            return fail(u, r->start, "oyl_upgrade's fixes overlap here (a bug in oyl_upgrade)");
        last = r->end;
        total = total - (r->end - r->start) + r->fix.after.len;
    }
    char *buf = oyl_arena_alloc(u->arena, total + 1, 1);
    if (!buf) return OYL_ERR_MEMORY;
    size_t o = 0, at = 0;
    for (size_t f = 0; f < u->nfixes; f++) {
        fix_rec *r = &u->fixes[f];
        if (!r->fix.fixed) continue;
        if (r->start > at) memcpy(buf + o, u->in + at, r->start - at);
        o += r->start - at;
        if (r->fix.after.len) memcpy(buf + o, r->fix.after.data, r->fix.after.len);
        o += r->fix.after.len;
        at = r->end;
    }
    if (u->len > at) memcpy(buf + o, u->in + at, u->len - at);
    o += u->len - at;
    buf[o] = '\0';
    *out = (oyl_str){ buf, o };
    return check(u, *out);
}

oyl_status oyl_upgrade(oyl_parser *p, unsigned flags, oyl_str *out, const oyl_fix **fixes,
                       size_t *nfixes) {
    if (!p || !out || !fixes || !nfixes) return OYL_ERR_INPUT;
    *out = (oyl_str){ NULL, 0 };
    *fixes = NULL;
    *nfixes = 0;
    upgrade u = { .p = p, .arena = oyl_parser_arena(p), .flags = flags };
    u.in = oyl_parser_input(p, &u.len);
    u.tmp = oyl_arena_new(4096);
    if (!u.tmp) {
        oyl_parser_fail(p, OYL_ERR_MEMORY, (oyl_mark){ 0, 0, 0 }, "out of memory");
        return OYL_ERR_MEMORY;
    }
    oyl_parser_get_warn(p, &u.user_fn, &u.user_data);
    oyl_parser_set_warn(p, hear, &u);

    oyl_status st = run(&u, out);
    if (st == OYL_OK) {
        oyl_fix *arr = oyl_arena_alloc(u.arena, (u.nfixes ? u.nfixes : 1) * sizeof *arr, _Alignof(oyl_fix));
        if (!arr) st = OYL_ERR_MEMORY;
        else {
            for (size_t f = 0; f < u.nfixes; f++) arr[f] = u.fixes[f].fix;
            *fixes = arr;
            *nfixes = u.nfixes;
        }
    }
    if (st == OYL_ERR_MEMORY)
        oyl_parser_fail(p, OYL_ERR_MEMORY, (oyl_mark){ 0, 0, 0 }, "out of memory");
    if (st != OYL_OK) *out = (oyl_str){ NULL, 0 };

    oyl_parser_set_warn(p, u.user_fn, u.user_data);
    for (size_t k = 0; k < u.ndocs; k++) {
        oyl_tree_free(u.docs[k].tree);
        free(u.docs[k].plan);
    }
    free(u.docs);
    free(u.fixes);
    free(u.heard);
    free(u.lines);
    free(u.scratch);
    free(u.cover);
    free(u.mkeys);
    free(u.mhashed);
    free(u.mk);
    if (u.go_in)
        for (size_t k = 0; k < u.ndocs; k++) oyl_tree_free(u.go_in[k]);
    free(u.go_in);
    if (u.go_arena) oyl_arena_free(u.go_arena);
    oyl_arena_free(u.tmp);
    if (u.big) oyl_arena_free(u.big);
    return st;
}
