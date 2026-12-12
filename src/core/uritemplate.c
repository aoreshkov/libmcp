/* SPDX-License-Identifier: Apache-2.0 */
#include "uritemplate.h"

typedef enum tmpl_op {
    OP_SIMPLE,    /* {x}   */
    OP_RESERVED,  /* {+x}  */
    OP_FRAGMENT,  /* {#x}  */
    OP_LABEL,     /* {.x}  */
    OP_PATH,      /* {/x}  */
    OP_PARAM,     /* {;x}  */
    OP_QUERY,     /* {?x}  */
    OP_QUERY_CONT /* {&x} */
} tmpl_op;

typedef struct tmpl_var {
    kamak_str name;
    uint32_t max_len; /* prefix modifier, in characters; 0 = none */
} tmpl_var;

typedef struct tmpl_part {
    bool is_expr;
    kamak_str literal;
    tmpl_op op;
    size_t first_var;
    size_t var_count;
} tmpl_part;

struct kamak__uritemplate {
    const kamak_allocator *alloc;
    char *text;
    tmpl_part *parts;
    size_t part_count;
    tmpl_var vars[KAMAK__URITEMPLATE_MAX_VARS];
    size_t var_count;
};

static bool is_alpha(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool is_digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

static bool is_hex(unsigned char c)
{
    return is_digit(c) || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

static bool is_unreserved(unsigned char c)
{
    return is_alpha(c) || is_digit(c) || c == '-' || c == '.' || c == '_' || c == '~';
}

static bool is_reserved(unsigned char c)
{
    switch (c) {
    case ':':
    case '/':
    case '?':
    case '#':
    case '[':
    case ']':
    case '@':
    case '!':
    case '$':
    case '&':
    case '\'':
    case '(':
    case ')':
    case '*':
    case '+':
    case ',':
    case ';':
    case '=':
        return true;
    default:
        return false;
    }
}

static char op_prefix(tmpl_op op)
{
    switch (op) {
    case OP_FRAGMENT:
        return '#';
    case OP_LABEL:
        return '.';
    case OP_PATH:
        return '/';
    case OP_PARAM:
        return ';';
    case OP_QUERY:
        return '?';
    case OP_QUERY_CONT:
        return '&';
    default:
        return 0;
    }
}

static char op_separator(tmpl_op op)
{
    switch (op) {
    case OP_LABEL:
        return '.';
    case OP_PATH:
        return '/';
    case OP_PARAM:
        return ';';
    case OP_QUERY:
    case OP_QUERY_CONT:
        return '&';
    default:
        return ',';
    }
}

/* ---- Compilation ---------------------------------------------------------- */

static kamak_status parse_expression(kamak__uritemplate *t, const char *s, size_t len,
                                     tmpl_part *part)
{
    size_t i = 0;
    part->is_expr = true;
    part->op = OP_SIMPLE;
    if (len > 0) {
        switch (s[0]) {
        case '+':
            part->op = OP_RESERVED;
            break;
        case '#':
            part->op = OP_FRAGMENT;
            break;
        case '.':
            part->op = OP_LABEL;
            break;
        case '/':
            part->op = OP_PATH;
            break;
        case ';':
            part->op = OP_PARAM;
            break;
        case '?':
            part->op = OP_QUERY;
            break;
        case '&':
            part->op = OP_QUERY_CONT;
            break;
        case '=':
        case ',':
        case '!':
        case '@':
        case '|':
            return KAMAK_ERR_UNSUPPORTED; /* reserved for future operator extensions */
        default:
            break;
        }
        if (part->op != OP_SIMPLE) {
            i = 1;
        }
    }
    part->first_var = t->var_count;
    for (;;) {
        size_t start = i;
        /* varname = varchar *( ["."] varchar ), varchar = ALPHA / DIGIT / "_" / pct-encoded */
        bool prev_dot = true;
        while (i < len) {
            unsigned char c = (unsigned char)s[i];
            if (is_alpha(c) || is_digit(c) || c == '_') {
                i++;
                prev_dot = false;
            } else if (c == '%' && i + 2 < len && is_hex((unsigned char)s[i + 1]) &&
                       is_hex((unsigned char)s[i + 2])) {
                i += 3;
                prev_dot = false;
            } else if (c == '.' && !prev_dot) {
                i++;
                prev_dot = true;
            } else {
                break;
            }
        }
        if (i == start || prev_dot) {
            return KAMAK_ERR_PARSE;
        }
        if (t->var_count == KAMAK__URITEMPLATE_MAX_VARS) {
            return KAMAK_ERR_LIMIT_EXCEEDED;
        }
        tmpl_var *v = &t->vars[t->var_count];
        v->name = (kamak_str){s + start, i - start};
        v->max_len = 0;
        for (size_t k = 0; k < t->var_count; k++) {
            if (kamak_str_eq(t->vars[k].name, v->name)) {
                return KAMAK_ERR_DUPLICATE_KEY;
            }
        }
        if (i < len && s[i] == '*') {
            return KAMAK_ERR_UNSUPPORTED;
        }
        if (i < len && s[i] == ':') {
            i++;
            uint32_t n = 0;
            size_t digits = 0;
            while (i < len && is_digit((unsigned char)s[i]) && digits < 4) {
                n = n * 10u + (uint32_t)(s[i] - '0');
                i++;
                digits++;
            }
            if (digits == 0 || n == 0 || (i < len && is_digit((unsigned char)s[i]))) {
                return KAMAK_ERR_PARSE;
            }
            v->max_len = n;
        }
        t->var_count++;
        if (i == len) {
            break;
        }
        if (s[i] != ',') {
            return KAMAK_ERR_PARSE;
        }
        i++;
    }
    part->var_count = t->var_count - part->first_var;
    return KAMAK_OK;
}

static bool literal_char_ok(unsigned char c)
{
    /* RFC 6570 section 2.1: no CTL, SP, DQUOTE, "'", "%" (unless pct-encoded),
       "<", ">", "\", "^", "`", "{", "|", "}". Non-ASCII (UTF-8) is allowed. */
    if (c <= 0x20 || c == 0x7f) {
        return false;
    }
    switch (c) {
    case '"':
    case '\'':
    case '<':
    case '>':
    case '\\':
    case '^':
    case '`':
    case '{':
    case '|':
    case '}':
        return false;
    default:
        return true;
    }
}

kamak_status kamak__uritemplate_compile(const kamak_allocator *alloc, kamak_str tmpl,
                                        kamak__uritemplate **out)
{
    if (out == NULL || (tmpl.ptr == NULL && tmpl.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (tmpl.len == 0) {
        return KAMAK_ERR_PARSE;
    }
    if (!kamak_utf8_valid(tmpl)) {
        return KAMAK_ERR_INVALID_UTF8;
    }
    kamak__uritemplate *t = kamak__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->alloc = alloc;
    t->text = kamak__malloc(alloc, tmpl.len);
    /* A template of n bytes has at most n parts. */
    t->parts = kamak__calloc(alloc, tmpl.len, sizeof *t->parts);
    if (t->text == NULL || t->parts == NULL) {
        kamak__uritemplate_free(t);
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(t->text, tmpl.ptr, tmpl.len);

    const char *s = t->text;
    size_t i = 0;
    kamak_status st = KAMAK_OK;
    while (i < tmpl.len && st == KAMAK_OK) {
        tmpl_part *part = &t->parts[t->part_count];
        if (s[i] == '{') {
            size_t close = i + 1;
            while (close < tmpl.len && s[close] != '}' && s[close] != '{') {
                close++;
            }
            if (close == tmpl.len || s[close] != '}') {
                st = KAMAK_ERR_PARSE;
                break;
            }
            st = parse_expression(t, s + i + 1, close - i - 1, part);
            i = close + 1;
        } else {
            size_t start = i;
            while (i < tmpl.len && s[i] != '{') {
                unsigned char c = (unsigned char)s[i];
                if (c == '%') {
                    if (i + 2 >= tmpl.len || !is_hex((unsigned char)s[i + 1]) ||
                        !is_hex((unsigned char)s[i + 2])) {
                        st = KAMAK_ERR_PARSE;
                        break;
                    }
                    i += 3;
                    continue;
                }
                if (!literal_char_ok(c)) {
                    st = KAMAK_ERR_PARSE;
                    break;
                }
                i++;
            }
            part->is_expr = false;
            part->literal = (kamak_str){s + start, i - start};
        }
        t->part_count++;
    }
    if (st != KAMAK_OK) {
        kamak__uritemplate_free(t);
        return st;
    }
    *out = t;
    return KAMAK_OK;
}

void kamak__uritemplate_free(kamak__uritemplate *t)
{
    if (t == NULL) {
        return;
    }
    kamak__free(t->alloc, t->parts);
    kamak__free(t->alloc, t->text);
    kamak__free(t->alloc, t);
}

size_t kamak__uritemplate_var_count(const kamak__uritemplate *t)
{
    return t->var_count;
}

kamak_str kamak__uritemplate_var_name(const kamak__uritemplate *t, size_t i)
{
    KAMAK__ASSERT(i < t->var_count);
    return t->vars[i].name;
}

/* ---- Matching ----------------------------------------------------------------- */

typedef struct match_ctx {
    const kamak__uritemplate *t;
    const char *uri;
    size_t len;
    kamak__uri_var *vars;
    uint32_t budget;
} match_ctx;

#define MATCH_BUDGET 20000u

static bool match_parts(match_ctx *m, size_t part, size_t pos);

/* Length of one value unit at pos (1 char, or 3 for "%XX"), or 0 if not allowed. */
static size_t unit_len(const match_ctx *m, size_t pos, tmpl_op op)
{
    unsigned char c = (unsigned char)m->uri[pos];
    if (c == '%') {
        return (pos + 2 < m->len && is_hex((unsigned char)m->uri[pos + 1]) &&
                is_hex((unsigned char)m->uri[pos + 2]))
                   ? 3
                   : 0;
    }
    if (op == OP_RESERVED || op == OP_FRAGMENT) {
        return (is_unreserved(c) || is_reserved(c)) ? 1 : 0;
    }
    if (op == OP_LABEL && c == '.') {
        return 0; /* the separator */
    }
    return is_unreserved(c) ? 1 : 0;
}

static void undefine_from(match_ctx *m, const tmpl_part *p, size_t k)
{
    for (; k < p->var_count; k++) {
        m->vars[p->first_var + k].defined = false;
        m->vars[p->first_var + k].value = (kamak_str){NULL, 0};
    }
}

/* Matches variable k of expression p starting at pos (after its prefix or separator). */
static bool match_item(match_ctx *m, size_t part, size_t k, size_t pos)
{
    if (m->budget == 0) {
        return false;
    }
    m->budget--;
    const tmpl_part *p = &m->t->parts[part];
    const tmpl_var *var = &m->t->vars[p->first_var + k];
    kamak__uri_var *out = &m->vars[p->first_var + k];
    size_t vstart = pos;

    if (p->op == OP_PARAM) {
        /* ";name" or ";name=value" */
        if (m->len - pos < var->name.len ||
            memcmp(m->uri + pos, var->name.ptr, var->name.len) != 0) {
            return false;
        }
        pos += var->name.len;
        if (pos < m->len && m->uri[pos] == '=') {
            pos++;
        } else {
            out->defined = true;
            out->value = (kamak_str){m->uri + pos, 0};
            if (k + 1 < p->var_count && pos < m->len && m->uri[pos] == ';' &&
                match_item(m, part, k + 1, pos + 1)) {
                return true;
            }
            undefine_from(m, p, k + 1);
            return match_parts(m, part + 1, pos);
        }
        vstart = pos;
    }

    /* Longest run of allowed units first, then shorter ones, one unit at a time. */
    size_t end = vstart;
    uint32_t chars = 0;
    while (end < m->len && (var->max_len == 0 || chars < var->max_len)) {
        size_t u = unit_len(m, end, p->op);
        if (u == 0) {
            break;
        }
        end += u;
        chars++;
    }
    for (;;) {
        out->defined = true;
        out->value = (kamak_str){m->uri + vstart, end - vstart};
        if (k + 1 < p->var_count && end < m->len && m->uri[end] == op_separator(p->op) &&
            match_item(m, part, k + 1, end + 1)) {
            return true;
        }
        undefine_from(m, p, k + 1);
        if (match_parts(m, part + 1, end)) {
            return true;
        }
        if (m->budget == 0 || end == vstart) {
            break;
        }
        /* Step back one unit. A '%' cannot be a hex digit, so "%XX" is unambiguous. */
        end -= (end - vstart >= 3 && m->uri[end - 3] == '%') ? 3 : 1;
    }
    out->defined = false;
    return false;
}

/* "?a=1&b=2" style: names in any order, each a template variable, at most once. */
static bool match_query(match_ctx *m, size_t part, size_t pos)
{
    const tmpl_part *p = &m->t->parts[part];
    undefine_from(m, p, 0);
    if (pos >= m->len || m->uri[pos] != op_prefix(p->op)) {
        return match_parts(m, part + 1, pos);
    }
    size_t i = pos + 1;
    for (;;) {
        size_t name_start = i;
        while (i < m->len && m->uri[i] != '=' && m->uri[i] != '&' && m->uri[i] != '#') {
            i++;
        }
        kamak_str name = {m->uri + name_start, i - name_start};
        kamak__uri_var *slot = NULL;
        for (size_t k = 0; k < p->var_count; k++) {
            if (kamak_str_eq(m->t->vars[p->first_var + k].name, name)) {
                slot = &m->vars[p->first_var + k];
                break;
            }
        }
        if (slot == NULL || slot->defined) {
            /* Not ours: the rest, from its '&' (or our '?'), may belong to the next
               expression, as in "{?q}{&n}". */
            if (name_start == pos + 1) {
                undefine_from(m, p, 0);
                return match_parts(m, part + 1, pos);
            }
            return match_parts(m, part + 1, name_start - 1);
        }
        size_t vstart = i;
        if (i < m->len && m->uri[i] == '=') {
            i++;
            vstart = i;
            while (i < m->len) {
                size_t u = unit_len(m, i, OP_QUERY);
                if (u == 0) {
                    break;
                }
                i += u;
            }
        }
        slot->defined = true;
        slot->value = (kamak_str){m->uri + vstart, i - vstart};
        if (i < m->len && m->uri[i] == '&') {
            i++;
            continue;
        }
        return match_parts(m, part + 1, i);
    }
}

static bool match_parts(match_ctx *m, size_t part, size_t pos)
{
    if (m->budget == 0) {
        return false;
    }
    m->budget--;
    if (part == m->t->part_count) {
        return pos == m->len;
    }
    const tmpl_part *p = &m->t->parts[part];
    if (!p->is_expr) {
        if (m->len - pos < p->literal.len ||
            memcmp(m->uri + pos, p->literal.ptr, p->literal.len) != 0) {
            return false;
        }
        return match_parts(m, part + 1, pos + p->literal.len);
    }
    if (p->op == OP_QUERY || p->op == OP_QUERY_CONT) {
        return match_query(m, part, pos);
    }
    char prefix = op_prefix(p->op);
    if (prefix != 0) {
        if (pos < m->len && m->uri[pos] == prefix && match_item(m, part, 0, pos + 1)) {
            return true;
        }
    } else if (match_item(m, part, 0, pos)) {
        return true;
    }
    /* Every variable of the expression undefined: it expands to nothing. */
    undefine_from(m, p, 0);
    return match_parts(m, part + 1, pos);
}

bool kamak__uritemplate_match(const kamak__uritemplate *t, kamak_str uri, kamak__uri_var *vars)
{
    if (t == NULL || vars == NULL || (uri.ptr == NULL && uri.len != 0)) {
        return false;
    }
    for (size_t i = 0; i < t->var_count; i++) {
        vars[i].name = t->vars[i].name;
        vars[i].value = (kamak_str){NULL, 0};
        vars[i].defined = false;
    }
    match_ctx m = {t, uri.ptr != NULL ? uri.ptr : "", uri.len, vars, MATCH_BUDGET};
    bool ok = match_parts(&m, 0, 0);
    if (!ok) {
        for (size_t i = 0; i < t->var_count; i++) {
            vars[i].defined = false;
            vars[i].value = (kamak_str){NULL, 0};
        }
    }
    return ok;
}

static unsigned hex_value(unsigned char c)
{
    if (is_digit(c)) {
        return (unsigned)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (unsigned)(c - 'a' + 10);
    }
    return (unsigned)(c - 'A' + 10);
}

kamak_status kamak__pct_decode(kamak_str in, char *out, size_t *out_len)
{
    if ((in.ptr == NULL && in.len != 0) || (out == NULL && in.len != 0) || out_len == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    size_t o = 0;
    for (size_t i = 0; i < in.len; i++) {
        unsigned char c = (unsigned char)in.ptr[i];
        if (c == '%') {
            if (i + 2 >= in.len || !is_hex((unsigned char)in.ptr[i + 1]) ||
                !is_hex((unsigned char)in.ptr[i + 2])) {
                return KAMAK_ERR_PARSE;
            }
            out[o++] = (char)((hex_value((unsigned char)in.ptr[i + 1]) << 4) |
                              hex_value((unsigned char)in.ptr[i + 2]));
            i += 2;
        } else {
            out[o++] = (char)c;
        }
    }
    *out_len = o;
    return KAMAK_OK;
}
