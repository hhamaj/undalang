/*
 * the unui module. programs that import "unui" get this file after the runtime
 *
 * a window shows an HTML template styled with CSS. the state is one Unda
 * value: a handler gets it and returns the next one, then the template runs
 * again. stylesheets are a subset of CSS that means the same as in a browser,
 * everything outside the subset is an error with a position
 *
 * a frame goes build (template to elements), style, layout, paint. all of it
 * lives in arenas outside the GC heap. the Unda values elements refer to are
 * kept alive by ui_held and ui_state, which are GC roots
 */
#include <SDL3/SDL.h>
#include <semaphore.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include <png.h>
#include <jpeglib.h>
#include <ctype.h>

/* arenas */

typedef struct UiChunk { struct UiChunk *next; size_t used, cap; _Alignas(16) char data[]; } UiChunk;
typedef struct { UiChunk *head; } UiArena;

static void *ui_new(UiArena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!a->head || a->head->used + n > a->head->cap) {
        size_t cap = n > 65536 ? n : 65536;
        UiChunk *c = u_xalloc(sizeof(UiChunk) + cap);
        c->cap = cap;
        c->next = a->head;
        a->head = c;
    }
    void *p = a->head->data + a->head->used;
    a->head->used += n;
    return p;
}

static void ui_free(UiArena *a) {
    for (UiChunk *c = a->head, *next; c; c = next) { next = c->next; free(c); }
    a->head = NULL;
}

static char *ui_strn(UiArena *a, const char *s, size_t n) {
    char *p = ui_new(a, n + 1);
    memcpy(p, s, n);
    return p;
}

/* sources and errors */

typedef struct { const char *file; const char *buf, *end; } UiSrc;

static void ui_loc(const UiSrc *src, const char *at) {
    int line = 1, col = 1;
    for (const char *p = src->buf; p < at; p++) {
        if (*p == '\n') { line++; col = 1; }
        else if (((unsigned char)*p & 0xC0) != 0x80) col++;
    }
    U_LOC(src->file, line, col);
}

static void ui_fail(const UiSrc *src, const char *at, const char *fmt, ...) __attribute__((noreturn, format(printf, 3, 4)));
static void ui_fail(const UiSrc *src, const char *at, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    ui_loc(src, at);
    u_panic("%s", msg);
}

/* the closest name within two edits, for "did you mean" */
static const char *ui_closest(const char *name, const char *const *names, size_t stride) {
    const char *best = NULL;
    size_t n = strlen(name), limit = n < 3 ? 1 : 2, d[40][40];
    if (n >= 39) return NULL;
    for (; *names; names = (const char *const *)((const char *)names + stride)) {
        size_t m = strlen(*names);
        if (m >= 39) continue;
        for (size_t i = 0; i <= n; i++)
            for (size_t j = 0; j <= m; j++) {
                if (!i || !j) { d[i][j] = i + j; continue; }
                size_t v = d[i - 1][j - 1] + (name[i - 1] != (*names)[j - 1]);
                if (d[i - 1][j] + 1 < v) v = d[i - 1][j] + 1;
                if (d[i][j - 1] + 1 < v) v = d[i][j - 1] + 1;
                d[i][j] = v;
            }
        if (d[n][m] <= limit) { limit = d[n][m] - (d[n][m] > 0); best = *names; }
    }
    return best;
}

static bool ui_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
static bool ui_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (unsigned char)c >= 0x80; }
static bool ui_digit(char c) { return c >= '0' && c <= '9'; }

/*
 * template expressions: Unda's names, literals, fields, indexes, calls and
 * operators. strings can use single quotes too since attributes use double
 */

typedef enum { X_VALUE, X_STR, X_NAME, X_FIELD, X_INDEX, X_CALL, X_NEG, X_NOT, X_BIN } UiExprKind;
typedef struct UiExpr {
    UiExprKind kind;
    const char *at, *text;
    UValue value;
    int op, argc;
    struct UiExpr *l, *r, *next;
} UiExpr;

typedef struct { UiSrc *src; const char *p, *end; UiArena *a; } UiParse;

typedef struct UiEnv { struct UiEnv *next; const char *name; UValue value; } UiEnv;

static UiExpr *ui_expr(UiParse *p, int min);

static void ui_skip(UiParse *p) { while (p->p < p->end && ui_space(*p->p)) p->p++; }
static bool ui_take(UiParse *p, const char *s) {
    size_t n = strlen(s);
    if ((size_t)(p->end - p->p) < n || memcmp(p->p, s, n)) return false;
    p->p += n;
    return true;
}

static char *ui_word(UiParse *p) {
    const char *s = p->p;
    while (p->p < p->end && (ui_alpha(*p->p) || (p->p > s && ui_digit(*p->p)))) p->p++;
    return p->p == s ? NULL : ui_strn(p->a, s, (size_t)(p->p - s));
}

static UiExpr *ui_node(UiParse *p, UiExprKind kind, const char *at) {
    UiExpr *x = ui_new(p->a, sizeof *x);
    x->kind = kind;
    x->at = at;
    return x;
}

static UiExpr *ui_primary(UiParse *p) {
    ui_skip(p);
    const char *at = p->p;
    if (p->p == p->end) ui_fail(p->src, at, "expected an expression");
    char c = *p->p;
    UiExpr *x;
    if (c == '(') {
        p->p++;
        x = ui_expr(p, 0);
        ui_skip(p);
        if (!ui_take(p, ")")) ui_fail(p->src, p->p, "expected )");
    } else if (c == '"' || c == '\'') {
        USb sb = {0};
        for (p->p++; p->p < p->end && *p->p != c; p->p++) {
            if (*p->p == '\\' && p->p + 1 < p->end) {
                p->p++;
                sb_putc(&sb, *p->p == 'n' ? '\n' : *p->p == 't' ? '\t' : *p->p);
            } else sb_putc(&sb, *p->p);
        }
        x = ui_node(p, X_STR, at);
        x->text = ui_strn(p->a, sb.buf ? sb.buf : "", sb.len);
        free(sb.buf);
        if (p->p == p->end) ui_fail(p->src, at, "unterminated string");
        p->p++;
    } else if (ui_digit(c)) {
        bool dot = false;
        while (p->p < p->end && (ui_digit(*p->p) || (*p->p == '.' && !dot && p->p + 1 < p->end && ui_digit(p->p[1])))) dot |= *p->p++ == '.';
        char *text = ui_strn(p->a, at, (size_t)(p->p - at));
        x = ui_node(p, X_VALUE, at);
        errno = 0;
        x->value = dot ? uv_float(strtod(text, NULL)) : uv_int(strtoll(text, NULL, 10));
        if (errno) ui_fail(p->src, at, "number out of range: %s", text);
    } else {
        char *name = ui_word(p);
        if (!name) ui_fail(p->src, at, "unexpected %c in an expression", c);
        x = ui_node(p, X_VALUE, at);
        if (!strcmp(name, "true")) x->value = uv_bool(true);
        else if (!strcmp(name, "false")) x->value = uv_bool(false);
        else if (!strcmp(name, "nil")) x->value = uv_nil();
        else { x->kind = X_NAME; x->text = name; }
    }
    for (;;) {
        ui_skip(p);
        const char *op = p->p;
        if (ui_take(p, ".")) {
            UiExpr *f = ui_node(p, X_FIELD, op);
            f->l = x;
            if (!(f->text = ui_word(p))) ui_fail(p->src, p->p, "expected a name after .");
            x = f;
        } else if (ui_take(p, "[")) {
            UiExpr *f = ui_node(p, X_INDEX, op);
            f->l = x;
            f->r = ui_expr(p, 0);
            ui_skip(p);
            if (!ui_take(p, "]")) ui_fail(p->src, p->p, "expected ]");
            x = f;
        } else if (ui_take(p, "(")) {
            UiExpr *f = ui_node(p, X_CALL, at), **tail = &f->r;
            f->l = x;
            ui_skip(p);
            while (!ui_take(p, ")")) {
                if (f->argc && !ui_take(p, ",")) ui_fail(p->src, p->p, "expected , or )");
                if (f->argc == 7) ui_fail(p->src, p->p, "too many arguments in a template call");
                *tail = ui_expr(p, 0);
                tail = &(*tail)->next;
                f->argc++;
                ui_skip(p);
            }
            x = f;
        } else return x;
    }
}

static UiExpr *ui_unary(UiParse *p) {
    ui_skip(p);
    const char *at = p->p;
    bool neg = ui_take(p, "-");
    if (!neg && !ui_take(p, "!")) return ui_primary(p);
    UiExpr *x = ui_node(p, neg ? X_NEG : X_NOT, at);
    x->l = ui_unary(p);
    return x;
}

static UiExpr *ui_expr(UiParse *p, int min) {
    static const struct { const char *text; int op, prec; } ops[] = {
        {"||", OP_OR, 1}, {"&&", OP_AND, 2}, {"==", OP_EQ, 3}, {"!=", OP_NE, 3}, {"<=", OP_LE, 4}, {">=", OP_GE, 4},
        {"<", OP_LT, 4}, {">", OP_GT, 4}, {"+", OP_ADD, 5}, {"-", OP_SUB, 5}, {"*", OP_MUL, 6}, {"/", OP_DIV, 6}, {"%", OP_MOD, 6}};
    UiExpr *l = ui_unary(p);
    for (;;) {
        ui_skip(p);
        const char *at = p->p;
        size_t i = 0;
        while (i < sizeof ops / sizeof *ops && !(ops[i].prec > min && ui_take(p, ops[i].text))) i++;
        if (i == sizeof ops / sizeof *ops) return l;
        UiExpr *x = ui_node(p, X_BIN, at);
        x->op = ops[i].op;
        x->l = l;
        x->r = ui_expr(p, ops[i].prec);
        l = x;
    }
}

static UiExpr *ui_whole_expr(UiSrc *src, UiArena *a, const char *s, const char *end) {
    UiParse p = {src, s, end, a};
    UiExpr *x = ui_expr(&p, 0);
    ui_skip(&p);
    if (p.p != end) ui_fail(src, p.p, "unexpected %c in an expression", *p.p);
    return x;
}

/* templates */

typedef struct UiPart { struct UiPart *next; const char *text; UiExpr *x; } UiPart;
/* onkeydown.ctrl.s="save", with .window it doesn't matter where the focus is */
typedef struct UiShortcut { struct UiShortcut *next; SDL_Keycode key, also; int mods; bool window, prevent; UiExpr *x; } UiShortcut;
typedef struct UiTpl {
    struct UiTpl *next, *first;
    const char *tag, *at, *type, *size_at[2];
    UiSrc *src;
    int order;
    UiPart *text, *id, *cls, *style, *placeholder, *source, *alt, *size[2]; /* size: width and height of img */
    char *var1, *var2;
    UiExpr *list, *key, *cond, *click, *submit, *input, *model;
    UiShortcut *keys;
    int branch; /* 1 u-if, 2 u-else-if, 3 u-else */
    bool disabled, virtual, autofocus;
} UiTpl;

static const char *const ui_tags[] = {"html", "body", "div", "section", "header", "footer", "main", "nav", "p", "h1", "h2", "h3",
    "ul", "li", "form", "span", "strong", "label", "button", "input", "br", "img", NULL};
static const char *const ui_attrs[] = {"id", "class", "style", "type", "placeholder", "disabled", "autofocus", "onclick", "oninput", "onsubmit", "onkeydown",
    "src", "alt", "width", "height",
    "u-for", "u-key", "u-virtual", "u-if", "u-else-if", "u-else", "u-model", NULL};

static const char *ui_tag(const char *name) {
    for (int i = 0; ui_tags[i]; i++) if (!strcmp(ui_tags[i], name)) return ui_tags[i];
    return NULL;
}

/* text with ${...} parts. entities only count outside of them */
static UiPart *ui_parts(UiSrc *src, UiArena *a, const char *s, const char *end) {
    static const struct { const char *name, *text; } entities[] = {
        {"&lt;", "<"}, {"&gt;", ">"}, {"&amp;", "&"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&nbsp;", "\xC2\xA0"}, {"&times;", "\xC3\x97"}};
    UiPart *first = NULL, **tail = &first;
    USb sb = {0};
    UiParse p = {src, s, end, a};
    for (;;) {
        bool code = p.p < end && ui_take(&p, "${");
        if ((p.p == end || code) && sb.len) {
            *tail = ui_new(a, sizeof(UiPart));
            (*tail)->text = ui_strn(a, sb.buf, sb.len);
            tail = &(*tail)->next;
            sb.len = 0;
        }
        if (code) {
            *tail = ui_new(a, sizeof(UiPart));
            (*tail)->x = ui_expr(&p, 0);
            tail = &(*tail)->next;
            ui_skip(&p);
            if (!ui_take(&p, "}")) ui_fail(src, p.p, "expected } after the expression");
            continue;
        }
        if (p.p == end) break;
        if (*p.p == '&') {
            size_t i = 0;
            while (i < sizeof entities / sizeof *entities && !ui_take(&p, entities[i].name)) i++;
            if (i < sizeof entities / sizeof *entities) { sb_puts(&sb, entities[i].text); continue; }
        }
        sb_putc(&sb, *p.p++);
    }
    free(sb.buf);
    return first;
}

enum { UI_CTRL = 1, UI_SHIFT = 2, UI_ALT = 4, UI_META = 8 };

/* name is the part of onkeydown.ctrl.s after onkeydown, at its place in the file. the names are Vue's, and
 * slash, period and equal are Alpine's for the signs an attribute can't have in its name */
static UiShortcut *ui_shortcut(UiParse *p, const char *name, const char *at) {
    static const struct { const char *name; SDL_Keycode key, also; } names[] = {
        {"enter", SDLK_RETURN, SDLK_KP_ENTER}, {"escape", SDLK_ESCAPE, 0}, {"esc", SDLK_ESCAPE, 0}, {"space", SDLK_SPACE, 0}, {"tab", SDLK_TAB, 0},
        {"delete", SDLK_DELETE, SDLK_BACKSPACE}, {"backspace", SDLK_BACKSPACE, 0}, {"insert", SDLK_INSERT, 0},
        {"up", SDLK_UP, 0}, {"down", SDLK_DOWN, 0}, {"left", SDLK_LEFT, 0}, {"right", SDLK_RIGHT, 0},
        {"home", SDLK_HOME, 0}, {"end", SDLK_END, 0}, {"page-up", SDLK_PAGEUP, 0}, {"page-down", SDLK_PAGEDOWN, 0},
        {"f1", SDLK_F1, 0}, {"f2", SDLK_F2, 0}, {"f3", SDLK_F3, 0}, {"f4", SDLK_F4, 0}, {"f5", SDLK_F5, 0}, {"f6", SDLK_F6, 0},
        {"f7", SDLK_F7, 0}, {"f8", SDLK_F8, 0}, {"f9", SDLK_F9, 0}, {"f10", SDLK_F10, 0}, {"f11", SDLK_F11, 0}, {"f12", SDLK_F12, 0},
        {"slash", SDLK_SLASH, 0}, {"period", SDLK_PERIOD, 0}, {"equal", SDLK_EQUALS, 0}, {NULL, 0, 0}};
    static const char *const mods[] = {"ctrl", "shift", "alt", "meta"};
    UiShortcut *k = ui_new(p->a, sizeof *k);
    for (const char *s = name; *s == '.';) {
        const char *part = ++s;
        size_t n = strcspn(part, ".");
        s += n;
        char *word = ui_strn(p->a, part, n);
        int mod = 0;
        while (mod < 4 && strcmp(word, mods[mod])) mod++;
        if (mod < 4) { k->mods |= 1 << mod; continue; }
        if (!strcmp(word, "window")) { k->window = true; continue; }
        if (!strcmp(word, "prevent")) { k->prevent = true; continue; }
        /* a single character stands for itself, but capitals are written with shift */
        int size = 0;
        SDL_Keycode key = n ? (SDL_Keycode)u_utf8_decode((const unsigned char *)word, n, &size) : 0, also = 0;
        if (!n || (size_t)size != n || (key >= 'A' && key <= 'Z')) key = 0;
        for (int i = 0; !key && names[i].name; i++) if (!strcmp(word, names[i].name)) { key = names[i].key; also = names[i].also; }
        if (!key) {
            const char *hint = n > 1 ? ui_closest(word, &names[0].name, sizeof *names) : NULL;
            ui_fail(p->src, at + (part - name), "onkeydown doesn't know the key \"%s\"%s%s%s", word, hint ? ", did you mean \"" : "", hint ? hint : "", hint ? "\"?" : "");
        }
        if (k->key) ui_fail(p->src, at + (part - name), "onkeydown takes one key, write a second attribute for \"%s\"", word);
        k->key = key;
        k->also = also;
    }
    if (!k->key) ui_fail(p->src, at - 9, "onkeydown needs a key, like onkeydown.escape");
    return k;
}

static void ui_attr(UiParse *p, UiTpl *t, const char *name, const char *at, const char *v, const char *end) {
    UiSrc *src = p->src;
#define UI_IS(s) (!strcmp(name, s))
    if (!v && !UI_IS("disabled") && !UI_IS("autofocus") && !UI_IS("u-else") && !UI_IS("u-virtual")) ui_fail(src, at, "%s needs a value", name);
    if (UI_IS("id")) t->id = ui_parts(src, p->a, v, end);
    else if (UI_IS("class")) t->cls = ui_parts(src, p->a, v, end);
    else if (UI_IS("style")) t->style = ui_parts(src, p->a, v, end);
    else if (UI_IS("placeholder")) t->placeholder = ui_parts(src, p->a, v, end);
    else if (UI_IS("disabled")) t->disabled = true;
    else if (UI_IS("autofocus")) t->autofocus = true;
    else if (UI_IS("u-virtual")) t->virtual = true;
    else if (UI_IS("src") || UI_IS("alt") || UI_IS("width") || UI_IS("height")) {
        if (strcmp(t->tag, "img")) ui_fail(src, at, "%s only works on img", name);
        UiPart *part = ui_parts(src, p->a, v, end);
        if (UI_IS("src")) t->source = part;
        else if (UI_IS("alt")) t->alt = part;
        else { t->size[UI_IS("height")] = part; t->size_at[UI_IS("height")] = v; }
    }
    else if (UI_IS("type")) {
        t->type = ui_strn(p->a, v, (size_t)(end - v));
        bool button = t->tag && !strcmp(t->tag, "button");
        if (strcmp(t->type, button ? "submit" : "text") && !(button && !strcmp(t->type, "button")))
            ui_fail(src, v, "type \"%s\" is not supported on %s", t->type, t->tag);
    } else if (UI_IS("onclick")) t->click = ui_whole_expr(src, p->a, v, end);
    else if (UI_IS("oninput")) t->input = ui_whole_expr(src, p->a, v, end);
    else if (UI_IS("onsubmit")) t->submit = ui_whole_expr(src, p->a, v, end);
    else if (!strncmp(name, "onkeydown", 9) && (!name[9] || name[9] == '.')) {
        UiShortcut *k = ui_shortcut(p, name + 9, at + 9);
        k->x = ui_whole_expr(src, p->a, v, end);
        k->next = t->keys;
        t->keys = k;
    } else if (UI_IS("u-key")) t->key = ui_whole_expr(src, p->a, v, end);
    else if (UI_IS("u-model")) {
        t->model = ui_whole_expr(src, p->a, v, end);
        UiExpr *x = t->model;
        int depth = 0;
        for (; x->kind == X_FIELD || x->kind == X_INDEX; x = x->l) depth++;
        if (x->kind != X_NAME || depth > 7) ui_fail(src, v, "u-model needs a field of the state, like \"draft\"");
        if (strcmp(t->tag, "input")) ui_fail(src, at, "u-model only works on input");
    } else if (UI_IS("u-if") || UI_IS("u-else-if")) {
        t->branch = UI_IS("u-if") ? 1 : 2;
        t->cond = ui_whole_expr(src, p->a, v, end);
    } else if (UI_IS("u-else")) t->branch = 3;
    else if (UI_IS("u-for")) {
        UiParse q = {src, v, end, p->a};
        ui_skip(&q);
        t->var1 = ui_word(&q);
        ui_skip(&q);
        if (t->var1 && ui_take(&q, ",")) { ui_skip(&q); t->var2 = ui_word(&q); ui_skip(&q); if (!t->var2) t->var1 = NULL; }
        if (!t->var1 || !ui_take(&q, "in") || q.p == end || !ui_space(*q.p))
            ui_fail(src, v, "u-for looks like \"item in items\" or \"i, item in items\"");
        t->list = ui_whole_expr(src, p->a, q.p, end);
    } else {
        const char *hint = ui_closest(name, ui_attrs, sizeof *ui_attrs);
        ui_fail(src, at, "attribute %s is not supported%s%s%s", name, hint ? ", did you mean \"" : "", hint ? hint : "", hint ? "\"?" : "");
    }
#undef UI_IS
}

static UiTpl *ui_nodes(UiParse *p, const UiTpl *parent, int *order) {
    UiTpl *first = NULL, **tail = &first;
    int chain = 0; /* the last element's branch, u-else has to follow one */
    while (p->p < p->end) {
        const char *at = p->p;
        if (ui_take(p, "<!--")) {
            while (p->p < p->end && !ui_take(p, "-->")) p->p++;
            continue;
        }
        if (ui_take(p, "</")) {
            char *name = ui_word(p);
            while (name && p->p < p->end && ui_digit(*p->p)) p->p++;
            size_t n = (size_t)(p->p - at - 2);
            if (!parent || n != strlen(parent->tag) || memcmp(at + 2, parent->tag, n))
                ui_fail(p->src, at, parent ? "expected </%s>" : "closing tag without an opening one%s", parent ? parent->tag : "");
            ui_skip(p);
            if (!ui_take(p, ">")) ui_fail(p->src, p->p, "expected >");
            return first;
        }
        UiTpl *t = ui_new(p->a, sizeof *t);
        t->at = at;
        t->src = p->src;
        t->order = ++*order;
        if (*p->p != '<' || p->p + 1 == p->end || !ui_alpha(p->p[1])) {
            /* a < that doesn't open a tag is text, and so is all of ${...} */
            int depth = 0;
            while (p->p < p->end) {
                if (!depth && p->p > at && *p->p == '<' && p->p + 1 < p->end && (ui_alpha(p->p[1]) || p->p[1] == '/' || p->p[1] == '!')) break;
                if (*p->p == '$' && p->p + 1 < p->end && p->p[1] == '{') { depth++; p->p++; }
                else if (*p->p == '}' && depth) depth--;
                p->p++;
            }
            t->text = ui_parts(p->src, p->a, at, p->p);
            if (!t->text) continue;
        } else {
            p->p++;
            const char *s = p->p;
            while (p->p < p->end && (ui_alpha(*p->p) || ui_digit(*p->p) || *p->p == '-')) p->p++;
            char *name = ui_strn(p->a, s, (size_t)(p->p - s));
            t->tag = ui_tag(name);
            if (!t->tag || t->tag == ui_tags[0] || t->tag == ui_tags[1]) {
                const char *hint = t->tag ? NULL : ui_closest(name, ui_tags + 2, sizeof *ui_tags);
                ui_fail(p->src, at, t->tag ? "leave <%s> out, a layout is what goes inside body%s%s%s" : "<%s> is not supported%s%s%s", name,
                    hint ? ", did you mean <" : "", hint ? hint : "", hint ? ">?" : "");
            }
            for (;;) {
                ui_skip(p);
                if (p->p == p->end) ui_fail(p->src, at, "<%s> is not closed with >", name);
                if (ui_take(p, "/>") || ui_take(p, ">")) break;
                const char *k = p->p;
                while (p->p < p->end && !ui_space(*p->p) && *p->p != '=' && *p->p != '>' && *p->p != '/') p->p++;
                if (p->p == k) ui_fail(p->src, k, "unexpected %c in <%s>", *k, name);
                char *attr = ui_strn(p->a, k, (size_t)(p->p - k));
                const char *v = NULL, *vend = NULL;
                if (ui_take(p, "=")) {
                    char q = p->p < p->end ? *p->p : 0;
                    if (q != '"' && q != '\'') ui_fail(p->src, p->p, "attribute values need quotes");
                    v = ++p->p;
                    while (p->p < p->end && *p->p != q) p->p++;
                    if (p->p == p->end) ui_fail(p->src, v - 1, "unterminated attribute value");
                    vend = p->p++;
                }
                ui_attr(p, t, attr, k, v, vend);
            }
            if (t->list && t->branch) ui_fail(p->src, at, "u-for and u-if can't share an element, put u-if on one inside or around it");
            if (t->key && !t->list) ui_fail(p->src, at, "u-key needs u-for");
            if (t->virtual && !t->list) ui_fail(p->src, at, "u-virtual needs u-for");
            if (t->branch >= 2 && chain != 1 && chain != 2) ui_fail(p->src, at, "u-else needs a u-if element right before it");
            chain = t->branch;
            if (!strcmp(name, "img") && !t->source) ui_fail(p->src, at, "<img> needs src");
            if (strcmp(name, "input") && strcmp(name, "br") && strcmp(name, "img") && p->p[-2] != '/') t->first = ui_nodes(p, t, order);
        }
        *tail = t;
        tail = &t->next;
    }
    if (parent) ui_fail(p->src, parent->at, "<%s> is never closed", parent->tag);
    return first;
}

/* CSS values and properties */

typedef enum { L_NONE, L_AUTO, L_PX, L_PCT, L_EM, L_REM, L_VW, L_VH, L_NUM } UiUnit;
typedef struct { UiUnit unit; float v; } UiLen;

typedef enum {
    P_VAR, P_RAW, P_DISPLAY, P_DIRECTION, P_WRAP, P_JUSTIFY, P_ALIGN, P_SELF, P_ROWGAP, P_COLGAP, P_GROW, P_SHRINK, P_BASIS,
    P_WIDTH, P_HEIGHT, P_MINW, P_MINH, P_MAXW, P_MAXH, P_MARGIN, P_MARGIN_END = P_MARGIN + 3, P_PADDING, P_PADDING_END = P_PADDING + 3,
    P_BWIDTH, P_BWIDTH_END = P_BWIDTH + 3, P_BSTYLE, P_BSTYLE_END = P_BSTYLE + 3, P_BCOLOR, P_BCOLOR_END = P_BCOLOR + 3,
    P_RADIUS, P_BG, P_COLOR, P_SIZE, P_WEIGHT, P_FAMILY, P_LINE, P_TALIGN, P_DECOR, P_OX, P_OY, P_SIZING, P_CURSOR, P_LIST,
    P_POSITION, P_INSET, P_INSET_END = P_INSET + 3, P_ZINDEX, P_FIT, P_CONTENT, P_SELECT
} UiProp;

typedef enum { K_BLOCK, K_FLEX, K_INLINE, K_INLINE_BLOCK, K_LIST_ITEM, K_NONE, K_ROW, K_COLUMN, K_NOWRAP, K_WRAP, K_START, K_END,
    K_CENTER, K_BETWEEN, K_AROUND, K_EVENLY, K_STRETCH, K_BASELINE, K_AUTO, K_SOLID, K_LEFT, K_RIGHT, K_UNDERLINE, K_THROUGH,
    K_VISIBLE, K_HIDDEN, K_SCROLL, K_CONTENT, K_BORDER, K_DEFAULT, K_POINTER, K_TEXT, K_DISC, K_STATIC, K_RELATIVE, K_ABSOLUTE, K_FIXED,
    K_FILL, K_CONTAIN, K_COVER, K_SCALE_DOWN, K_INHERIT } UiKw;
static const char *const ui_keywords[] = {"block", "flex", "inline", "inline-block", "list-item", "none", "row", "column", "nowrap", "wrap",
    "flex-start", "flex-end", "center", "space-between", "space-around", "space-evenly", "stretch", "baseline", "auto", "solid", "left", "right",
    "underline", "line-through", "visible", "hidden", "scroll", "content-box", "border-box", "default", "pointer", "text", "disc", "static", "relative", "absolute", "fixed",
    "fill", "contain", "cover", "scale-down", "inherit"};

#define KW(k) (1ull << (k))
#define UI_LEN 1      /* px, em, rem, vw, vh, 0 */
#define UI_PCT 2
#define UI_NEG 4
#define UI_NUM 8
#define UI_COL 16
#define UI_FAM 32
typedef struct { const char *name; UiProp prop; int kinds; uint64_t keywords; } UiPropDef;
#define UI_SIDES(p, s, prop, kinds, kw) {p "-top" s, prop, kinds, kw}, {p "-right" s, prop + 1, kinds, kw}, {p "-bottom" s, prop + 2, kinds, kw}, {p "-left" s, prop + 3, kinds, kw}
#define UI_ALIGNS (KW(K_START) | KW(K_END) | KW(K_CENTER) | KW(K_STRETCH) | KW(K_BASELINE))
#define UI_OVERFLOWS (KW(K_VISIBLE) | KW(K_HIDDEN) | KW(K_AUTO) | KW(K_SCROLL))
static const UiPropDef ui_props[] = {
    {"display", P_DISPLAY, 0, KW(K_BLOCK) | KW(K_FLEX) | KW(K_INLINE) | KW(K_INLINE_BLOCK) | KW(K_LIST_ITEM) | KW(K_NONE)},
    {"flex-direction", P_DIRECTION, 0, KW(K_ROW) | KW(K_COLUMN)}, {"flex-wrap", P_WRAP, 0, KW(K_NOWRAP) | KW(K_WRAP)},
    {"justify-content", P_JUSTIFY, 0, KW(K_START) | KW(K_END) | KW(K_CENTER) | KW(K_BETWEEN) | KW(K_AROUND) | KW(K_EVENLY)},
    {"align-items", P_ALIGN, 0, UI_ALIGNS}, {"align-self", P_SELF, 0, UI_ALIGNS | KW(K_AUTO)},
    {"row-gap", P_ROWGAP, UI_LEN, 0}, {"column-gap", P_COLGAP, UI_LEN, 0},
    {"flex-grow", P_GROW, UI_NUM, 0}, {"flex-shrink", P_SHRINK, UI_NUM, 0}, {"flex-basis", P_BASIS, UI_LEN | UI_PCT, KW(K_AUTO)},
    {"width", P_WIDTH, UI_LEN | UI_PCT, KW(K_AUTO)}, {"height", P_HEIGHT, UI_LEN | UI_PCT, KW(K_AUTO)},
    {"min-width", P_MINW, UI_LEN | UI_PCT, KW(K_AUTO)}, {"min-height", P_MINH, UI_LEN | UI_PCT, KW(K_AUTO)},
    {"max-width", P_MAXW, UI_LEN | UI_PCT, KW(K_NONE)}, {"max-height", P_MAXH, UI_LEN | UI_PCT, KW(K_NONE)},
    UI_SIDES("margin", "", P_MARGIN, UI_LEN | UI_PCT | UI_NEG, KW(K_AUTO)), UI_SIDES("padding", "", P_PADDING, UI_LEN | UI_PCT, 0),
    UI_SIDES("border", "-width", P_BWIDTH, UI_LEN, 0), UI_SIDES("border", "-style", P_BSTYLE, 0, KW(K_SOLID) | KW(K_NONE)),
    UI_SIDES("border", "-color", P_BCOLOR, UI_COL, 0),
    {"border-radius", P_RADIUS, UI_LEN | UI_PCT, 0}, {"background-color", P_BG, UI_COL, 0}, {"color", P_COLOR, UI_COL, KW(K_INHERIT)},
    {"font-size", P_SIZE, UI_LEN | UI_PCT, KW(K_INHERIT)}, {"font-weight", P_WEIGHT, UI_NUM, KW(K_INHERIT)}, {"font-family", P_FAMILY, UI_FAM, KW(K_INHERIT)},
    {"line-height", P_LINE, UI_LEN | UI_PCT | UI_NUM, KW(K_INHERIT)},
    {"text-align", P_TALIGN, 0, KW(K_LEFT) | KW(K_RIGHT) | KW(K_CENTER)}, {"text-decoration", P_DECOR, 0, KW(K_NONE) | KW(K_UNDERLINE) | KW(K_THROUGH)},
    {"overflow-x", P_OX, 0, UI_OVERFLOWS}, {"overflow-y", P_OY, 0, UI_OVERFLOWS},
    {"box-sizing", P_SIZING, 0, KW(K_CONTENT) | KW(K_BORDER)}, {"cursor", P_CURSOR, 0, KW(K_AUTO) | KW(K_DEFAULT) | KW(K_POINTER) | KW(K_TEXT)},
    {"user-select", P_SELECT, 0, KW(K_AUTO) | KW(K_NONE) | KW(K_TEXT)},
    {"list-style-type", P_LIST, 0, KW(K_NONE) | KW(K_DISC)},
    {"position", P_POSITION, 0, KW(K_STATIC) | KW(K_RELATIVE) | KW(K_ABSOLUTE) | KW(K_FIXED)},
    {"top", P_INSET, UI_LEN | UI_PCT | UI_NEG, KW(K_AUTO)}, {"right", P_INSET + 1, UI_LEN | UI_PCT | UI_NEG, KW(K_AUTO)},
    {"bottom", P_INSET + 2, UI_LEN | UI_PCT | UI_NEG, KW(K_AUTO)}, {"left", P_INSET + 3, UI_LEN | UI_PCT | UI_NEG, KW(K_AUTO)},
    {"z-index", P_ZINDEX, UI_NUM | UI_NEG, KW(K_AUTO)},
    {"align-content", P_CONTENT, 0, KW(K_START) | KW(K_END) | KW(K_CENTER) | KW(K_BETWEEN) | KW(K_AROUND) | KW(K_EVENLY) | KW(K_STRETCH)},
    {"object-fit", P_FIT, 0, KW(K_FILL) | KW(K_CONTAIN) | KW(K_COVER) | KW(K_NONE) | KW(K_SCALE_DOWN)},
    /* shorthands, see ui_declare */
    {"margin", P_RAW, 0, 0}, {"padding", P_RAW, 0, 0}, {"border", P_RAW, 0, 0}, {"border-width", P_RAW, 0, 0}, {"border-style", P_RAW, 0, 0},
    {"border-color", P_RAW, 0, 0}, {"border-top", P_RAW, 0, 0}, {"border-right", P_RAW, 0, 0}, {"border-bottom", P_RAW, 0, 0},
    {"border-left", P_RAW, 0, 0}, {"background", P_RAW, 0, 0}, {"flex", P_RAW, 0, 0}, {"gap", P_RAW, 0, 0}, {"overflow", P_RAW, 0, 0},
    {"list-style", P_RAW, 0, 0}, {"inset", P_RAW, 0, 0}, {NULL, P_RAW, 0, 0}};

/* prop P_RAW keeps name and text until var() can be filled in, P_VAR is --name */
typedef struct UiDecl {
    struct UiDecl *next;
    UiProp prop;
    UiLen len;
    int kw; /* -1 when the value isn't a keyword */
    uint32_t color;
    const char *name, *text;
    UiSrc *src;
    const char *at;
} UiDecl;

typedef struct { UiArena *a; UiSrc *src; const char *at; UiDecl **tail; const char *name; } UiDecls; /* name: what the file says, for errors */

static const struct { const char *name; uint32_t rgba; } ui_colors[] = {
    {"transparent", 0}, {"black", 0x000000ff}, {"white", 0xffffffff}, {"red", 0xff0000ff}, {"green", 0x008000ff}, {"blue", 0x0000ffff},
    {"yellow", 0xffff00ff}, {"orange", 0xffa500ff}, {"purple", 0x800080ff}, {"gray", 0x808080ff}, {"grey", 0x808080ff}, {"silver", 0xc0c0c0ff},
    {"maroon", 0x800000ff}, {"olive", 0x808000ff}, {"lime", 0x00ff00ff}, {"aqua", 0x00ffffff}, {"cyan", 0x00ffffff}, {"teal", 0x008080ff},
    {"navy", 0x000080ff}, {"fuchsia", 0xff00ffff}, {"magenta", 0xff00ffff}, {"pink", 0xffc0cbff}, {"brown", 0xa52a2aff}, {"gold", 0xffd700ff},
    {"tomato", 0xff6347ff}, {"crimson", 0xdc143cff}, {"indigo", 0x4b0082ff}, {"violet", 0xee82eeff}, {"salmon", 0xfa8072ff}, {"coral", 0xff7f50ff},
    {"steelblue", 0x4682b4ff}, {"skyblue", 0x87ceebff}, {"royalblue", 0x4169e1ff}, {"slategray", 0x708090ff}, {"tan", 0xd2b48cff},
    {"lightgray", 0xd3d3d3ff}, {"darkgray", 0xa9a9a9ff}, {"dimgray", 0x696969ff}, {"whitesmoke", 0xf5f5f5ff}, {"gainsboro", 0xdcdcdcff},
    {"lightblue", 0xadd8e6ff}, {"lightgreen", 0x90ee90ff}, {"darkred", 0x8b0000ff}, {"darkgreen", 0x006400ff}, {"darkblue", 0x00008bff}};

static bool ui_color(const char *s, uint32_t *out) {
    size_t n = strlen(s);
    if (*s == '#') {
        uint32_t v = 0;
        if (n != 4 && n != 5 && n != 7 && n != 9) return false;
        for (size_t i = 1; i < n; i++) {
            char c = s[i] | 0x20;
            int d = ui_digit(s[i]) ? s[i] - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0) return false;
            v = n <= 5 ? v << 8 | (uint32_t)(d * 17) : v << 4 | (uint32_t)d;
        }
        *out = n == 4 || n == 7 ? v << 8 | 0xff : v;
        return true;
    }
    if (!strncmp(s, "rgb(", 4) || !strncmp(s, "rgba(", 5)) {
        double v[4] = {0, 0, 0, 1};
        const char *p = strchr(s, '(') + 1;
        int i = 0;
        for (; i < 4; i++) {
            char *e;
            v[i] = strtod(p, &e);
            if (e == p) return false;
            if (*e == '%') { v[i] *= i == 3 ? 0.01 : 2.55; e++; }
            while (*e == ' ' || *e == ',' || *e == '/') e++;
            p = e;
            if (*p == ')') { i++; break; }
        }
        if (i < 3 || strcmp(p, ")")) return false;
        *out = 0;
        for (int j = 0; j < 4; j++) {
            double c = j == 3 ? v[j] * 255 : v[j];
            *out = *out << 8 | (uint32_t)lround(c < 0 ? 0 : c > 255 ? 255 : c);
        }
        return true;
    }
    for (size_t i = 0; i < sizeof ui_colors / sizeof *ui_colors; i++)
        if (!strcasecmp(ui_colors[i].name, s)) { *out = ui_colors[i].rgba; return true; }
    return false;
}

static bool ui_length(const char *s, int kinds, UiLen *out) {
    static const struct { const char *name; UiUnit unit; } units[] = {{"px", L_PX}, {"em", L_EM}, {"rem", L_REM}, {"vw", L_VW}, {"vh", L_VH}};
    if (!ui_digit(*s) && *s != '-' && *s != '.' && *s != '+') return false;
    char *e;
    float v = strtof(s, &e);
    if (e == s || !isfinite(v) || (v < 0 && !(kinds & UI_NEG))) return false;
    if (!*e && (kinds & UI_NUM)) { *out = (UiLen){L_NUM, v}; return true; }
    if (!*e && v == 0 && (kinds & UI_LEN)) { *out = (UiLen){L_PX, 0}; return true; }
    if (!strcmp(e, "%") && (kinds & UI_PCT)) { *out = (UiLen){L_PCT, v}; return true; }
    if (kinds & UI_LEN)
        for (size_t i = 0; i < sizeof units / sizeof *units; i++)
            if (!strcmp(units[i].name, e)) { *out = (UiLen){units[i].unit, v}; return true; }
    return false;
}

static const UiPropDef *ui_prop(const char *name) {
    for (const UiPropDef *d = ui_props; d->name; d++) if (!strcmp(d->name, name)) return d;
    return NULL;
}

static int ui_keyword(const char *s) {
    if (!strcmp(s, "start")) return K_START;
    if (!strcmp(s, "end")) return K_END;
    if (!strcmp(s, "normal")) return -1;
    for (int i = 0; i <= K_INHERIT; i++) if (!strcmp(ui_keywords[i], s)) return i;
    return -1;
}

/* whether s is a value of d, and which */
static bool ui_value(const UiPropDef *d, const char *s, UiDecl *out) {
    out->prop = d->prop;
    out->kw = ui_keyword(s);
    if (out->kw >= 0 && (d->keywords & KW(out->kw))) return true;
    out->kw = -1;
    if ((d->kinds & UI_COL) && ui_color(s, &out->color)) return true;
    if (d->prop == P_WEIGHT && (!strcmp(s, "normal") || !strcmp(s, "bold"))) { out->len = (UiLen){L_NUM, *s == 'b' ? 700 : 400}; return true; }
    if (d->prop == P_LINE && !strcmp(s, "normal")) { out->len = (UiLen){L_AUTO, 0}; return true; }
    if (d->kinds & UI_FAM) { out->text = s; return true; }
    return ui_length(s, d->kinds, &out->len) && (d->prop != P_ZINDEX || out->len.v == floorf(out->len.v));
}

static void ui_put(UiDecls *o, const char *name, const char *value) {
    UiDecl *d = ui_new(o->a, sizeof *d);
    d->src = o->src;
    d->at = o->at;
    if (!ui_value(ui_prop(name), value, d)) ui_fail(o->src, o->at, "%s doesn't support \"%s\"", o->name, value);
    *o->tail = d;
    o->tail = &d->next;
}

/* checks one declaration and adds it, shorthands as their longhands */
static void ui_declare(UiDecls *o, const char *name, const char *value) {
    static const char *const sides[] = {"top", "right", "bottom", "left"};
    o->name = name;
    bool custom = !strncmp(name, "--", 2);
    if (custom || strstr(value, "var(")) {
        const UiPropDef *def = custom ? NULL : ui_prop(name);
        if (custom || def) {
            UiDecl *d = ui_new(o->a, sizeof *d);
            *d = (UiDecl){.prop = custom ? P_VAR : P_RAW, .name = name, .text = value, .src = o->src, .at = o->at};
            *o->tail = d;
            o->tail = &d->next;
            return;
        }
    }
    const UiPropDef *def = ui_prop(name);
    if (!def) {
        const char *hint = ui_closest(name, &ui_props[0].name, sizeof *ui_props);
        ui_fail(o->src, o->at, "%s is not supported%s%s%s", name, hint ? ", did you mean \"" : "", hint ? hint : "", hint ? "\"?" : "");
    }
    if (def->prop != P_RAW) { ui_put(o, name, value); return; }

    char *v[5];
    int n = 0;
    for (const char *p = value; *p;) {
        const char *s = p;
        for (int depth = 0; *p && (depth || *p != ' '); p++) depth += (*p == '(') - (*p == ')');
        if (n == 5) break;
        v[n++] = ui_strn(o->a, s, (size_t)(p - s));
        while (*p == ' ') p++;
    }
    char full[64];
    const char *dash = strchr(name, '-');
    bool inset = !strcmp(name, "inset"), four = inset || !strcmp(name, "margin") || !strcmp(name, "padding") || !strcmp(name, "border-width") || !strcmp(name, "border-style") || !strcmp(name, "border-color");
    if (four && n >= 1 && n <= 4) {
        for (int i = 0; i < 4; i++) {
            if (inset) snprintf(full, sizeof full, "%s", sides[i]);
            else snprintf(full, sizeof full, "%.*s-%s%s", (int)strcspn(name, "-"), name, sides[i], dash ? dash : "");
            ui_put(o, full, v[n == 1 ? 0 : n == 2 ? i % 2 : n == 3 ? (i == 3 ? 1 : i) : i]);
        }
    } else if (!strncmp(name, "border", 6) && n <= 3 && !four) {
        const char *part[3] = {"3px", "none", "currentcolor"};
        static const char *const suffix[] = {"width", "style", "color"};
        for (int i = 0; i < n; i++) {
            UiDecl tmp;
            int k = 0;
            for (; k < 3; k++) {
                snprintf(full, sizeof full, "border-top-%s", suffix[k]);
                if (ui_value(ui_prop(full), v[i], &tmp)) break;
            }
            if (k == 3) ui_fail(o->src, o->at, "%s doesn't support \"%s\"", name, v[i]);
            part[k] = v[i];
        }
        for (int i = 0; i < 4; i++) {
            if (dash && strcmp(dash + 1, sides[i])) continue;
            for (int k = 0; k < 3; k++) {
                snprintf(full, sizeof full, "border-%s-%s", sides[i], suffix[k]);
                if (strcmp(part[k], "currentcolor")) ui_put(o, full, part[k]);
            }
        }
    } else if (!strcmp(name, "background") && n == 1) ui_put(o, "background-color", !strcmp(v[0], "none") ? "transparent" : v[0]);
    else if (!strcmp(name, "list-style") && n == 1) ui_put(o, "list-style-type", v[0]);
    else if (!strcmp(name, "gap") && n <= 2) {
        ui_put(o, "row-gap", v[0]);
        ui_put(o, "column-gap", v[n - 1]);
    } else if (!strcmp(name, "overflow") && n <= 2) {
        ui_put(o, "overflow-x", v[0]);
        ui_put(o, "overflow-y", v[n - 1]);
    } else if (!strcmp(name, "flex") && n >= 1 && n <= 3) {
        UiLen l;
        bool none = !strcmp(v[0], "none"), automatic = !strcmp(v[0], "auto"), num = ui_length(v[0], UI_NUM, &l);
        bool shrink = n > 1 && ui_length(v[1], UI_NUM, &l);
        if (!num && !none && !automatic && n > 1) ui_fail(o->src, o->at, "flex takes grow, shrink and basis in that order");
        ui_put(o, "flex-grow", none ? "0" : num ? v[0] : "1");
        ui_put(o, "flex-shrink", none ? "0" : shrink ? v[1] : "1");
        ui_put(o, "flex-basis", none || automatic ? "auto" : !num ? v[0] : n == 3 ? v[2] : n == 2 && !shrink ? v[1] : "0%");
    } else ui_fail(o->src, o->at, "%s doesn't support \"%s\"", name, value);
}

/* stylesheets */

#define UI_HOVER 1
#define UI_FOCUS 2
#define UI_ACTIVE 4
#define UI_FIRST 8
#define UI_LAST 16
#define UI_ROOT 32
#define UI_DISABLED 64
typedef struct UiCompound { struct UiCompound *left; bool child; const char *tag, *id, *cls[4]; int pseudo; } UiCompound;
typedef struct UiRule { struct UiRule *next; UiCompound *sel; int weight; UiDecl *decls; } UiRule;

static void ui_css_skip(UiParse *p) {
    for (;;) {
        ui_skip(p);
        const char *at = p->p;
        if (!ui_take(p, "/*")) return;
        while (!ui_take(p, "*/")) if (p->p++ >= p->end) ui_fail(p->src, at, "comment is never closed");
    }
}

static char *ui_css_name(UiParse *p) {
    const char *s = p->p;
    while (p->p < p->end && (ui_alpha(*p->p) || ui_digit(*p->p) || *p->p == '-')) p->p++;
    if (p->p == s) ui_fail(p->src, s, "expected a name");
    return ui_strn(p->a, s, (size_t)(p->p - s));
}

static UiCompound *ui_selector(UiParse *p, int *weight) {
    static const struct { const char *name; int bit; } pseudos[] = {{"hover", UI_HOVER}, {"focus", UI_FOCUS}, {"active", UI_ACTIVE},
        {"first-child", UI_FIRST}, {"last-child", UI_LAST}, {"root", UI_ROOT}, {"disabled", UI_DISABLED}};
    UiCompound *c = NULL;
    bool child = false;
    *weight = 0;
    for (;;) {
        ui_css_skip(p);
        if (p->p == p->end || *p->p == '{' || *p->p == ',') {
            if (!c || child) ui_fail(p->src, p->p < p->end ? p->p : p->end, "expected a selector");
            return c;
        }
        if (c && !child && ui_take(p, ">")) { child = true; continue; }
        UiCompound *n = ui_new(p->a, sizeof *n);
        n->left = c;
        n->child = child;
        child = false;
        c = n;
        const char *start = p->p;
        if (ui_alpha(*p->p)) {
            char *name = ui_css_name(p);
            if (!(n->tag = ui_tag(name))) ui_fail(p->src, start, "element %s is not supported", name);
            *weight += 1;
        } else ui_take(p, "*");
        for (;;) {
            const char *at = p->p;
            if (ui_take(p, "#")) { n->id = ui_css_name(p); *weight += 10000; }
            else if (ui_take(p, ".")) {
                int k = 0;
                while (k < 4 && n->cls[k]) k++;
                if (k == 4) ui_fail(p->src, at, "more than 4 classes in one selector");
                n->cls[k] = ui_css_name(p);
                *weight += 100;
            } else if (ui_take(p, ":")) {
                char *name = p->p < p->end && *p->p == ':' ? ":" : ui_css_name(p);
                size_t k = 0;
                while (k < sizeof pseudos / sizeof *pseudos && strcmp(pseudos[k].name, name)) k++;
                if (k == sizeof pseudos / sizeof *pseudos) ui_fail(p->src, at, "selector :%s is not supported", name);
                n->pseudo |= pseudos[k].bit;
                *weight += 100;
            } else break;
        }
        if (p->p == start) ui_fail(p->src, start, "selector %c is not supported", *start);
    }
}

/* declarations up to end or a closing brace */
static UiDecl *ui_declarations(UiParse *p) {
    UiDecl *first = NULL;
    UiDecls out = {p->a, p->src, NULL, &first, NULL};
    for (;;) {
        ui_css_skip(p);
        while (ui_take(p, ";")) ui_css_skip(p);
        if (p->p == p->end || *p->p == '}') return first;
        out.at = p->p;
        char *name = ui_css_name(p);
        ui_css_skip(p);
        if (!ui_take(p, ":")) ui_fail(p->src, p->p, "expected : after %s", name);
        USb sb = {0};
        for (;;) {
            if (p->p < p->end && ui_take(p, "/*")) { p->p -= 2; ui_css_skip(p); }
            if (p->p == p->end || *p->p == ';' || *p->p == '}') break;
            if (*p->p == '{') ui_fail(p->src, out.at, "expected ; after %s", name);
            if (ui_space(*p->p)) { if (sb.len && sb.buf[sb.len - 1] != ' ') sb_putc(&sb, ' '); }
            else sb_putc(&sb, *p->p);
            p->p++;
        }
        while (sb.len && sb.buf[sb.len - 1] == ' ') sb.len--;
        char *value = ui_strn(p->a, sb.buf ? sb.buf : "", sb.len);
        free(sb.buf);
        if (!*value) ui_fail(p->src, out.at, "%s has no value", name);
        ui_declare(&out, name, value);
    }
}

/* adds a sheet's rules to list, which stays sorted by weight then order */
static void ui_rules(UiSrc *src, UiArena *a, UiRule **list, int origin) {
    UiParse p = {src, src->buf, src->end, a};
    for (;;) {
        ui_css_skip(&p);
        if (p.p == p.end) return;
        if (*p.p == '@') ui_fail(src, p.p, "@ rules are not supported");
        UiRule *group = NULL;
        do {
            UiRule *r = ui_new(a, sizeof *r);
            r->sel = ui_selector(&p, &r->weight);
            r->weight += origin;
            r->next = group;
            group = r;
        } while (ui_take(&p, ","));
        const char *open = p.p;
        if (!ui_take(&p, "{")) ui_fail(src, p.p, "expected {");
        UiDecl *decls = ui_declarations(&p);
        if (!ui_take(&p, "}")) ui_fail(src, open, "{ is never closed");
        while (group) {
            UiRule *r = group, **at = list;
            group = r->next;
            r->decls = decls;
            while (*at && (*at)->weight <= r->weight) at = &(*at)->next;
            r->next = *at;
            *at = r;
        }
    }
}

/* what a browser starts with, limited to the elements and properties here */
static const char ui_defaults[] =
    "html, body, div, section, header, footer, main, nav, p, h1, h2, h3, ul, form { display: block }"
    "body { margin: 8px } p { margin: 1em 0 } ul { margin: 1em 0; padding-left: 40px } li { display: list-item }"
    "h1 { font-size: 2em; margin: 0.67em 0; font-weight: bold } h2 { font-size: 1.5em; margin: 0.83em 0; font-weight: bold }"
    "h3 { font-size: 1.17em; margin: 1em 0; font-weight: bold } strong { font-weight: bold }"
    "button, input { display: inline-block; font-family: sans-serif; font-size: 13.3333px; font-weight: normal; line-height: normal; color: black }"
    "button { box-sizing: border-box; padding: 1px 6px; border: 2px solid #6b6b6b; border-radius: 3px; background: #efefef; text-align: center; cursor: default }"
    "button:hover { background: #e5e5e5 } button:active { background: #f5f5f5 } button:disabled { color: #a0a0a0; border-color: #c8c8c8 }"
    "input { padding: 1px 2px; border: 2px solid #767676; background: white; text-align: left; cursor: text }";

/* elements */

typedef struct UiVar { struct UiVar *next; const char *name, *text; } UiVar;

typedef struct {
    /* inherited */
    uint32_t color;
    float size;
    int weight, talign, decor, list, cursor, select;
    const char *family;
    UiLen line; /* L_AUTO normal, L_NUM times the font size, L_PX */
    /* not inherited */
    int display, dir, wrap, justify, align, self, ox, oy, sizing, pos, z, fit, content;
    bool z_set;
    UiLen inset[4];
    float rowgap, colgap, grow, shrink;
    UiLen basis, w, h, minw, minh, maxw, maxh, margin[4], pad[4], radius;
    float bw[4];
    int bstyle[4];
    uint32_t bcolor[4], bg;
    bool bcolor_set[4];
} UiStyle;

typedef struct UiEl UiEl;
typedef enum { I_WORD, I_ATOM, I_OPEN, I_CLOSE, I_BREAK, I_OUT } UiItemKind; /* I_OUT: a mark where an absolute box would be */
/* a piece of a line. brk: a line may end before it, space: the gap there.
 * y is the baseline, the line reaches from above it to below it. the bytes
 * from a to b are selected, more: and so is what comes after the word */
typedef struct { UiItemKind kind; UiEl *el; const char *s; int n; float w, space; bool brk, more; float x, y, above, below; int a, b; } UiItem;
typedef struct { UiEl *el; float x, y, w, h; } UiFrag;
typedef struct { float pos, neg; } UiMargin;

struct UiEl {
    UiEl *parent, *first, *last, *next, *prev;
    const UiTpl *tpl;
    const char *tag, *text, *id, *cls; /* tag is NULL for text and anonymous boxes */
    const char *inl, *value;
    struct UiImage *img; /* NULL when it cannot be shown, then its alt text is a child */
    const struct UiKeep *rows; /* stands in for the rows of this list that weren't built, room high */
    float room;
    int row, nrows; /* the first of those rows and how many */
    UiLen size[2]; /* the width and height attributes, which any style overrides */
    UiEnv *env;
    uint64_t key;
    int state;
    UiStyle st;
    UiVar *vars;
    /* layout. x and y are relative to the box this one is laid out in */
    bool lines, through, gathered;
    float x, y, w, h, ax, ay, base, sh, imin, imax, cmin; /* cmin: min-content without the width property */
    float mar[4], pad[4];
    UiMargin mt, mb;
    UiItem *items;
    int nitems, nfrags;
    UiFrag *frags;
    /* for absolute boxes: where they'd be in the flow, relative to the box
     * they'd be in. at is that box's part (0 start, 0.5 center, 1 end) */
    struct { float x, y, w, h, atx, aty; } flow;
    bool inline_flow; /* was inline before position: absolute made it a block */
    float in[4]; /* the arguments of the last layout, to skip repeats */
    bool laid;
};

/* fonts and glyphs */

typedef struct UiFace { struct UiFace *next; const char *family; bool bold; FT_Face ft; } UiFace;
typedef struct { uint64_t key; int x, y, w, h, left, top; float adv; } UiSprite;
#define UI_ATLAS 1024
#define UI_SPRITES 16384

/* what was in an input before a change */
typedef struct UiUndo { struct UiUndo *next; int caret, anchor; char text[]; } UiUndo;

typedef struct UiKeep {
    struct UiKeep *next;
    uint64_t key;
    float scroll;
    int caret, anchor; /* what's between them is selected */
    float shift; /* how far the text of an input is scrolled */
    UiUndo *undo[2]; /* and redo */
    uint64_t now; /* the text the last change left. a handler that sets another one ends the history */
    enum { E_OTHER, E_TYPE, E_DELETE } last; /* typing goes on as one change until the caret is moved */
    /* a u-virtual list as the last layout measured it: lines of cols rows, pitch
     * apart. top is where the first one starts in the box that scrolls */
    uint64_t scroller;
    float top, view, pitch, rowh, mt, mb;
    int cols, probe;
    bool warned;
} UiKeep;

/* an end of a selection outside of inputs. key is the text node or UI_START or
 * UI_END, list and row are where to find it while u-virtual doesn't build it */
typedef struct { uint64_t key; int at; uint64_t list; int row; } UiEnd;

/* the rows of one u-for */
typedef struct UiList {
    struct UiList *next;
    const UiTpl *tpl;
    UiEl *parent, *first;
    UiKeep *keep; /* only with u-virtual */
    int from, to, n; /* the rows that were built, out of n */
} UiList;

typedef struct {
    SDL_Window *win;
    SDL_Renderer *ren;
    SDL_Texture *atlas;
    char *layout_path, *style_path;
    int64_t layout_time, style_time;
    UiArena layout_mem, style_mem, frame_mem;
    UiArena stale; /* replaced files the current tree still points into */
    UiTpl *tpl;
    UiRule *rules;
    UiEl *root;
    UValue handlers;
    float vw, vh, scale;
    uint64_t hot, active, focus;
    float mx, my;
    UiKeep *keep;
    char *error;
    UiList *lists; /* this frame's */
    bool again; /* one of them needs other rows than it has */
    uint64_t dragged; /* the element whose scroll bar the mouse holds, drag_at from the top of its thumb */
    float drag_at;
    /* the text selected outside of inputs, from where the mouse went down to
     * where it is now. selecting: 1 while it's down, 2 in an input. grain: 1 by
     * character, 2 by word after a double click, 3 by paragraph after a triple
     * one, pressed is the word or paragraph that started it */
    UiEnd sel[2], pressed[2];
    int grain;
    int selecting;
    uint64_t select_box; /* what scrolls when the mouse leaves it */
    double select_tick;
    bool outside; /* the mouse left while its button is down, see ui_follow_outside */
    bool copying; /* build the selected rows of u-virtual lists too */
    UiEl *wants_focus; /* the first element with autofocus */
    char *show; /* unui.scroll_to: the element around the row, and where it was called */
    int64_t show_row;
    const char *show_file;
    int show_line, show_col;
    bool no_text; /* a .prevent handler took the key, so what it types is dropped */
    bool edited; /* the text in the focused input was typed, so the caret is right */
    bool lifted; /* some element is painted out of order, see ui_lift */
    int running; /* background jobs whose result isn't in yet */
    bool dirty, undrawn, quit, moved;
    int cursor;
    SDL_Cursor *cursors[3];
    /* the quads waiting to be drawn */
    SDL_Vertex *verts;
    int *index;
    int nquads, capquads;
    int px, py, ph; /* where the atlas is free */
    double build_ms, style_ms, layout_ms, paint_ms;
} Ui;

static Ui *ui = NULL;
static UValue ui_state, ui_held;
static UValue ui_builtin_vals[32];
static const char *ui_builtin_names[32];
static const char *ui_dir = "."; /* the program's directory, set by the generated code */

/* files `unda build` put into the program, by the path they had */
typedef struct UiFile { const char *path, *data; size_t len; } UiFile;
static const UiFile *ui_files; /* set by the generated code, ends with a NULL path */

static const UiFile *ui_embedded(const char *path) {
    const UiFile *f = ui_files;
    while (f && f->path && strcmp(f->path, path)) f++;
    return f && f->path ? f : NULL;
}

static FILE *ui_open(const char *path) {
    const UiFile *f = ui_embedded(path);
    return f ? fmemopen((void *)f->data, f->len, "r") : fopen(path, "rbe");
}

/* when a file was last changed, 0 when it can't be read or never changes */
static int64_t ui_mtime(const char *path) {
    struct stat st;
    if (!path || ui_embedded(path) || stat(path, &st) || st.st_size == 0) return 0; /* an editor is halfway through saving */
    return (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
}
static FT_Library ui_ft;
static UiFace *ui_faces = NULL;
static UiSprite *ui_sprites = NULL;
static int ui_nsprites = 0;

static UiFace *ui_face(const char *family, bool bold) {
    for (UiFace *f = ui_faces; f; f = f->next)
        if (f->bold == bold && (f->family == family || !strcmp(f->family, family))) return f;
    FcPattern *pat = FcPatternCreate();
    for (const char *p = family; *p;) {
        while (*p == ' ' || *p == ',' || *p == '"' || *p == '\'') p++;
        size_t n = strcspn(p, ",\"'");
        char name[128];
        snprintf(name, sizeof name, "%.*s", (int)n, p);
        /* what Chromium's default settings map the generic names to */
        const char *real = !strcmp(name, "sans-serif") ? "Arial" : !strcmp(name, "serif") ? "Times New Roman" : name;
        if (*name) FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)real);
        p += n;
    }
    FcPatternAddInteger(pat, FC_WEIGHT, bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
    FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res;
    FcPattern *match = FcFontMatch(NULL, pat, &res);
    FcChar8 *file = NULL;
    int index = 0;
    UiFace *f = u_xalloc(sizeof *f);
    f->family = strdup(family);
    f->bold = bold;
    if (!match || FcPatternGetString(match, FC_FILE, 0, &file) != FcResultMatch) u_panic("no usable font found");
    FcPatternGetInteger(match, FC_INDEX, 0, &index);
    if (FT_New_Face(ui_ft, (const char *)file, index, &f->ft)) u_panic("cannot open font %s", (const char *)file);
    FcPatternDestroy(match);
    FcPatternDestroy(pat);
    f->next = ui_faces;
    ui_faces = f;
    return f;
}

static UiFace *ui_font(const UiStyle *st) { return ui_face(st->family, st->weight >= 600); }

/* streaming, because SDL's software renderer compresses a static texture again
 * and again: 2 ms a frame for the atlas, and twice the memory */
static SDL_Texture *ui_texture(int w, int h) {
    return SDL_CreateTexture(ui->ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
}

/* room for a w*h sprite in the atlas */
static UiSprite *ui_sprite(uint64_t key, int w, int h, bool *fresh) {
    size_t i = (key * 0x9E3779B97F4A7C15ull) >> 50;
    for (; ui_sprites[i].key; i = (i + 1) % UI_SPRITES)
        if (ui_sprites[i].key == key) { *fresh = false; return &ui_sprites[i]; }
    *fresh = true;
    UiSprite *s = &ui_sprites[i];
    if (w > 0) {
        if (ui->px + w + 1 > UI_ATLAS) { ui->px = 1; ui->py += ui->ph + 1; ui->ph = 0; }
        if (ui->py + h + 1 > UI_ATLAS || w > UI_ATLAS - 2 || ui_nsprites > UI_SPRITES / 2) return NULL;
        s->x = ui->px;
        s->y = ui->py;
        ui->px += w + 1;
        if (h > ui->ph) ui->ph = h;
    }
    s->key = key;
    s->w = w;
    s->h = h;
    ui_nsprites++;
    return s;
}

static void ui_upload(const UiSprite *s, const unsigned char *alpha, int pitch) {
    if (s->w <= 0 || s->h <= 0) return;
    uint32_t *px = u_xalloc((size_t)s->w * (size_t)s->h * 4);
    for (int y = 0; y < s->h; y++)
        for (int x = 0; x < s->w; x++) px[y * s->w + x] = 0x00ffffffu | (uint32_t)alpha[y * pitch + x] << 24;
    SDL_UpdateTexture(ui->atlas, &(SDL_Rect){s->x, s->y, s->w, s->h}, px, s->w * 4);
    free(px);
}

static void ui_atlas_reset(void) {
    memset(ui_sprites, 0, UI_SPRITES * sizeof(UiSprite));
    ui_nsprites = 0;
    ui->px = 4;
    ui->py = 1;
    ui->ph = 2;
    uint32_t white[4] = {~0u, ~0u, ~0u, ~0u};
    SDL_UpdateTexture(ui->atlas, &(SDL_Rect){1, 1, 2, 2}, white, 8);
}

static void ui_flush(void);

/* sub is the quarter of a pixel the glyph starts at */
static const UiSprite *ui_glyph(UiFace *f, float size, int32_t r, int sub) {
    static const UiSprite none;
    int px = (int)lroundf(size * ui->scale * 64);
    uint64_t key = 1ull << 63 | ((uint64_t)(uintptr_t)f >> 4 & 0x3fffff) << 41 | (uint64_t)(px & 0x3ffff) << 23 | (uint64_t)sub << 21 | (uint64_t)r;
    bool fresh;
    UiSprite *s = ui_sprite(key, 0, 0, &fresh);
    if (!fresh) return s;
    /* not there yet, take the slot back until the size is known */
    s->key = 0;
    ui_nsprites--;
    FT_Set_Char_Size(f->ft, 0, px, 72, 72);
    if (FT_Load_Char(f->ft, (FT_ULong)r, FT_LOAD_TARGET_LIGHT)) return &none;
    FT_GlyphSlot g = f->ft->glyph;
    if (g->format == FT_GLYPH_FORMAT_OUTLINE) FT_Outline_Translate(&g->outline, sub * 16, 0);
    if (FT_Render_Glyph(g, FT_RENDER_MODE_NORMAL)) return &none;
    s = ui_sprite(key, (int)g->bitmap.width, (int)g->bitmap.rows, &fresh);
    if (!s) {
        ui_flush();
        ui_atlas_reset();
        if (!(s = ui_sprite(key, (int)g->bitmap.width, (int)g->bitmap.rows, &fresh))) return &none;
    }
    s->left = g->bitmap_left;
    s->top = g->bitmap_top;
    s->adv = (float)g->linearHoriAdvance / 65536 / ui->scale;
    if (g->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) ui_upload(s, g->bitmap.buffer, g->bitmap.pitch);
    return s;
}

static float ui_width(const UiStyle *st, const char *s, int n) {
    UiFace *f = ui_font(st);
    float w = 0;
    for (int i = 0, size; i < n; i += size) w += ui_glyph(f, st->size, u_utf8_decode((const unsigned char *)s + i, (size_t)(n - i), &size), 0)->adv;
    return w;
}

/* how far a line of this text reaches above and below the baseline */
static void ui_metrics(const UiStyle *st, float *asc, float *desc, float *above, float *below) {
    FT_Face ft = ui_font(st)->ft;
    float em = st->size / (float)ft->units_per_EM;
    *asc = roundf((float)ft->ascender * em);
    *desc = roundf((float)-ft->descender * em);
    float gap = roundf(fmaxf(0, (float)(ft->height - ft->ascender + ft->descender) * em));
    float line = st->line.unit == L_AUTO ? *asc + *desc + gap : st->line.unit == L_NUM ? st->line.v * st->size : st->line.v;
    *above = *asc + floorf((line - *asc - *desc) / 2);
    *below = line - *above;
}

/* evaluation */

static UValue ui_eval(UiSrc *src, UiExpr *x, UiEnv *env);

static UValue ui_lookup(UiSrc *src, UiExpr *x, UiEnv *env) {
    for (; env; env = env->next) if (!strcmp(env->name, x->text)) return env->value;
    if (ui_state.tag == U_STRUCT) {
        int i = u_field_index(ui_state.as.st->def, x->text);
        if (i >= 0) return ui_state.as.st->fields[i];
    }
    UMap *maps[] = {ui_state.tag == U_MAP ? ui_state.as.m : NULL, ui->handlers.as.m};
    UValue key = uv_cstr(x->text);
    for (int i = 0; i < 2; i++) {
        int64_t at = maps[i] ? u_map_find(maps[i], key) : -1;
        if (at >= 0) return maps[i]->entries[at].value;
    }
    ui_loc(src, x->at);
    for (int i = 0; i < 32; i++) {
        if (!ui_builtin_names[i]) {
            ui_builtin_vals[i] = u_global_builtin(x->text);
            ui_builtin_names[i] = ((UFn *)ui_builtin_vals[i].as.fn)->name;
        }
        if (!strcmp(ui_builtin_names[i], x->text)) return ui_builtin_vals[i];
    }
    return u_global_builtin(x->text);
}

static UValue ui_eval(UiSrc *src, UiExpr *x, UiEnv *env) {
    UValue l, r;
    switch (x->kind) {
    case X_VALUE: return x->value;
    case X_STR: return uv_cstr(x->text);
    case X_NAME: return ui_lookup(src, x, env);
    case X_FIELD:
        l = ui_eval(src, x->l, env);
        ui_loc(src, x->at);
        return u_member(l, x->text);
    case X_INDEX:
        l = ui_eval(src, x->l, env);
        r = ui_eval(src, x->r, env);
        ui_loc(src, x->at);
        return u_index(l, r);
    case X_NOT: return u_not(ui_eval(src, x->l, env));
    case X_NEG:
        l = ui_eval(src, x->l, env);
        ui_loc(src, x->at);
        return u_neg(l);
    case X_CALL: {
        UValue fn = ui_eval(src, x->l, env), argv[8];
        int n = 0;
        for (UiExpr *a = x->r; a; a = a->next) { argv[n] = ui_eval(src, a, env); u_escape(argv[n++]); }
        ui_loc(src, x->at);
        return u_call(fn, n, argv);
    }
    case X_BIN:
        l = ui_eval(src, x->l, env);
        if (x->op == OP_AND && !u_truthy(l)) return uv_bool(false);
        if (x->op == OP_OR && u_truthy(l)) return uv_bool(true);
        r = ui_eval(src, x->r, env);
        ui_loc(src, x->at);
        return u_binop(x->op, l, r);
    }
    return uv_nil();
}

static char *ui_text(UiSrc *src, UiPart *part, UiEnv *env) {
    if (!part) return NULL;
    USb sb = {0};
    for (; part; part = part->next) {
        if (part->text) sb_puts(&sb, part->text);
        else {
            UValue v = ui_eval(src, part->x, env);
            u_inspect_to(&sb, v);
        }
    }
    char *s = ui_strn(&ui->frame_mem, sb.buf ? sb.buf : "", sb.len);
    free(sb.buf);
    return s;
}

/* build: runs the template against the state */

static uint64_t ui_hash(uint64_t h, const void *data, size_t n) {
    const unsigned char *p = data;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ? h : 1;
}

/*
 * images
 *
 * the size comes from the file's header while the layout is built, so nothing
 * jumps around later. a thread decodes, scales to the pixels on screen and
 * rounds the corners. only those pixels stay in memory, a big photo in a small
 * box costs what the box costs
 */

typedef struct UiImage {
    struct UiImage *next;
    char *path;
    int64_t mtime;
    int w, h; /* 0 when the file can't be shown */
    struct UiPic *pics;
} UiImage;

/* an image as one box shows it. the thread owns a busy one */
typedef struct UiPic {
    struct UiPic *next, *sibling, *queue;
    const char *path;
    int w, h, fit, radius; /* in device pixels */
    float scale;
    enum { PIC_NEW, PIC_BUSY, PIC_DONE, PIC_READY, PIC_FAILED } state;
    uint32_t *pixels;
    SDL_Texture *tex;
    UiImage *img;
    uint64_t seen; /* the last frame it was on screen */
} UiPic;

#define UI_PIC_BYTES (32 << 20) /* what may stay for images that scrolled away */
#define UI_MAX_PIXELS (64 << 20)

static UiImage *ui_images[1024]; /* never freed, a changed file gets a new entry */
static UiPic *ui_pics = NULL, *ui_pic_queue = NULL;
static uint64_t ui_drawn = 0; /* frames */
static pthread_mutex_t ui_pic_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ui_pic_wake = PTHREAD_COND_INITIALIZER;

typedef struct { int w, h, turn; unsigned char *rgba; char error[JMSG_LENGTH_MAX]; } UiBitmap; /* turn: EXIF orientation */
typedef struct { struct jpeg_error_mgr pub; jmp_buf jb; } UiJpegError;

static void ui_jpeg_fail(j_common_ptr c) { longjmp(((UiJpegError *)c->err)->jb, 1); }
static void ui_jpeg_warn(j_common_ptr c) { (void)c; } /* a damaged file shows as far as it goes */

/* the orientation a camera notes in EXIF, 1 is upright */
static int ui_exif(const unsigned char *p, size_t n) {
    if (n < 14 || memcmp(p, "Exif\0\0", 6)) return 1;
    p += 6;
    n -= 6;
    bool le = *p == 'I';
#define U16(at) ((size_t)(le ? p[at] | p[(at) + 1] << 8 : p[at] << 8 | p[(at) + 1]))
    size_t ifd = le ? U16(4) | U16(6) << 16 : U16(4) << 16 | U16(6);
    if (ifd > n - 2) return 1;
    size_t count = U16(ifd);
    for (size_t at = ifd + 2; count-- && at + 12 <= n; at += 12)
        if (U16(at) == 0x112) { size_t v = U16(at + 8); return v >= 1 && v <= 8 ? (int)v : 1; }
#undef U16
    return 1;
}

/* reads the size, or everything when the box to fill is given. b->error says why not */
static bool ui_jpeg(FILE *f, UiBitmap *b, int box_w, int box_h) {
    struct jpeg_decompress_struct c;
    UiJpegError err;
    unsigned char *volatile line = NULL;
    c.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = ui_jpeg_fail;
    err.pub.output_message = ui_jpeg_warn;
    if (setjmp(err.jb)) {
        err.pub.format_message((j_common_ptr)&c, b->error);
        jpeg_destroy_decompress(&c);
        free(line);
        return false;
    }
    jpeg_create_decompress(&c);
    jpeg_stdio_src(&c, f);
    jpeg_save_markers(&c, JPEG_APP0 + 1, 0xFFFF);
    jpeg_read_header(&c, TRUE);
    b->turn = 1;
    for (jpeg_saved_marker_ptr m = c.marker_list; m; m = m->next)
        if (m->marker == JPEG_APP0 + 1 && b->turn == 1) b->turn = ui_exif(m->data, m->data_length);
    b->w = (int)c.image_width;
    b->h = (int)c.image_height;
    if (box_w && (int64_t)b->w * b->h <= UI_MAX_PIXELS) {
        /* the decoder can skip detail that's too fine for the box */
        if (b->turn > 4) { int t = box_w; box_w = box_h; box_h = t; }
        c.scale_num = c.scale_denom = 1;
        while (c.scale_denom < 8 && b->w / (int)c.scale_denom / 2 >= box_w && b->h / (int)c.scale_denom / 2 >= box_h) c.scale_denom *= 2;
        bool cmyk = c.num_components == 4;
        c.out_color_space = cmyk ? JCS_CMYK : JCS_RGB;
        jpeg_start_decompress(&c);
        b->w = (int)c.output_width;
        b->h = (int)c.output_height;
        b->rgba = u_xalloc((size_t)b->w * (size_t)b->h * 4);
        line = u_xalloc((size_t)b->w * 4);
        for (int y = 0; y < b->h; y++) {
            JSAMPROW row = line;
            jpeg_read_scanlines(&c, &row, 1);
            unsigned char *to = b->rgba + (size_t)y * (size_t)b->w * 4;
            for (int x = 0; x < b->w; x++) {
                for (int k = 0; k < 3; k++) {
                    if (!cmyk) { to[x * 4 + k] = row[x * 3 + k]; continue; }
                    /* Adobe writes ink inverted */
                    int ink = row[x * 4 + k], black = row[x * 4 + 3];
                    if (!c.saw_Adobe_marker) { ink = 255 - ink; black = 255 - black; }
                    to[x * 4 + k] = (unsigned char)(ink * black / 255);
                }
                to[x * 4 + 3] = 255;
            }
        }
    }
    jpeg_destroy_decompress(&c);
    free(line);
    return !*b->error;
}

static bool ui_png(FILE *f, UiBitmap *b, bool decode) {
    png_image im = {.version = PNG_IMAGE_VERSION};
    bool ok = png_image_begin_read_from_stdio(&im, f);
    b->turn = 1;
    if (ok) {
        b->w = (int)im.width;
        b->h = (int)im.height;
        if (decode && (int64_t)im.width * im.height <= UI_MAX_PIXELS) {
            im.format = PNG_FORMAT_RGBA;
            b->rgba = u_xalloc(PNG_IMAGE_SIZE(im));
            ok = png_image_finish_read(&im, NULL, b->rgba, 0, NULL);
        }
    }
    if (!ok) snprintf(b->error, sizeof b->error, "%s", im.message);
    png_image_free(&im);
    return ok;
}

static bool ui_decode(const char *path, UiBitmap *b, int box_w, int box_h) {
    unsigned char magic[4] = {0};
    *b = (UiBitmap){0};
    FILE *f = ui_open(path);
    if (!f) { snprintf(b->error, sizeof b->error, "%s", strerror(errno)); return false; }
    size_t n = fread(magic, 1, 4, f);
    rewind(f);
    bool ok = false;
    if (n == 4 && !memcmp(magic, "\x89PNG", 4)) ok = ui_png(f, b, box_w > 0);
    else if (n == 4 && !memcmp(magic, "\xFF\xD8\xFF", 3)) ok = ui_jpeg(f, b, box_w, box_h);
    else snprintf(b->error, sizeof b->error, "only PNG and JPEG are supported");
    fclose(f);
    if (ok && (int64_t)b->w * b->h > UI_MAX_PIXELS) { snprintf(b->error, sizeof b->error, "more than 64 megapixels"); ok = false; }
    if (!ok) { free(b->rgba); b->rgba = NULL; }
    return ok;
}

/* turns the pixels upright */
static void ui_turn(UiBitmap *b) {
    if (b->turn == 1) return;
    int w = b->w, h = b->h, dw = b->turn > 4 ? h : w, dh = b->turn > 4 ? w : h;
    uint32_t *from = (uint32_t *)b->rgba, *to = u_xalloc((size_t)w * (size_t)h * 4);
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++) {
            int sx = b->turn > 4 ? y : x, sy = b->turn > 4 ? x : y;
            if (b->turn == 2 || b->turn == 3 || b->turn == 7 || b->turn == 8) sx = w - 1 - sx;
            if (b->turn == 3 || b->turn == 4 || b->turn == 6 || b->turn == 7) sy = h - 1 - sy;
            to[(size_t)y * (size_t)dw + (size_t)x] = from[(size_t)sy * (size_t)w + (size_t)sx];
        }
    free(b->rgba);
    b->rgba = (unsigned char *)to;
    b->w = dw;
    b->h = dh;
    b->turn = 1;
}

/* where the whole image goes for its object-fit, in device pixels from the box's corner */
static SDL_Rect ui_fitted(const UiPic *p, int w, int h) {
    float x = (float)p->w / (float)w, y = (float)p->h / (float)h, s = p->scale;
    if (p->fit == K_FILL) return (SDL_Rect){0, 0, p->w, p->h};
    if (p->fit == K_COVER) s = fmaxf(x, y);
    else if (p->fit == K_CONTAIN) s = fminf(x, y);
    else if (p->fit == K_SCALE_DOWN) s = fminf(s, fminf(x, y));
    float fw = (float)w * s, fh = (float)h * s, left = ((float)p->w - fw) / 2, top = ((float)p->h - fh) / 2;
    SDL_Rect r = {(int)roundf(left), (int)roundf(top), 0, 0};
    r.w = (int)fmaxf(1, roundf(left + fw) - (float)r.x);
    r.h = (int)fmaxf(1, roundf(top + fh) - (float)r.y);
    return r;
}

/* the source pixels that make up output pixel at, out of size drawn from n at offset */
static int ui_filter(int at, int offset, int size, int n, int *first, float *weights) {
    float step = (float)n / (float)size, reach = fmaxf(1, step), center = ((float)(at - offset) + 0.5f) * step, sum = 0;
    if (at < offset || at >= offset + size) return 0;
    int lo = (int)fmaxf(0, floorf(center - reach)), hi = (int)fminf((float)n, ceilf(center + reach)), count = 0;
    for (int i = lo; i < hi; i++) {
        float w = 1 - fabsf((float)i + 0.5f - center) / reach;
        if (w <= 0) { if (count) break; continue; }
        if (!count) *first = i;
        weights[count++] = w;
        sum += w;
    }
    for (int i = 0; i < count; i++) weights[i] /= sum;
    return count;
}

/* scales with a triangle filter, crops to the box and rounds its corners */
static uint32_t *ui_scale_pic(const UiPic *p, const UiBitmap *b) {
    SDL_Rect r = ui_fitted(p, p->img->w, p->img->h); /* b may be smaller already */
    int W = p->w, H = p->h, most = 2 * (b->w / r.w + b->h / r.h) + 8;
    uint32_t *out = u_xalloc((size_t)W * (size_t)H * 4);
    float *weights = u_xalloc((size_t)most * sizeof *weights), *row = u_xalloc((size_t)b->w * 4 * sizeof *row);
    float *across = u_xalloc((size_t)W * (size_t)most * sizeof *across);
    int *first = u_xalloc((size_t)W * sizeof *first), *count = u_xalloc((size_t)W * sizeof *count);
    for (int x = 0; x < W; x++) count[x] = ui_filter(x, r.x, r.w, b->w, &first[x], across + (size_t)x * (size_t)most);
    for (int y = 0; y < H; y++) {
        int top = 0, n = ui_filter(y, r.y, r.h, b->h, &top, weights);
        if (!n) continue;
        memset(row, 0, (size_t)b->w * 4 * sizeof *row);
        for (int i = 0; i < n; i++) {
            const unsigned char *s = b->rgba + (size_t)(top + i) * (size_t)b->w * 4;
            for (int x = 0; x < b->w * 4; x += 4) {
                float a = weights[i] * (float)s[x + 3];
                row[x] += a * (float)s[x];
                row[x + 1] += a * (float)s[x + 1];
                row[x + 2] += a * (float)s[x + 2];
                row[x + 3] += a;
            }
        }
        for (int x = 0; x < W; x++) {
            float v[4] = {0};
            for (int i = 0; i < count[x]; i++)
                for (int k = 0; k < 4; k++) v[k] += across[(size_t)x * (size_t)most + (size_t)i] * row[(first[x] + i) * 4 + k];
            float a = v[3], R = (float)p->radius;
            float cx = fmaxf(R - (float)x - 0.5f, (float)x + 0.5f - (float)W + R), cy = fmaxf(R - (float)y - 0.5f, (float)y + 0.5f - (float)H + R);
            if (cx > 0 && cy > 0) v[3] *= fmaxf(0, fminf(1, R - hypotf(cx, cy) + 0.5f));
            if (a <= 0) continue;
            out[(size_t)y * (size_t)W + (size_t)x] = (uint32_t)(v[3] + 0.5f) << 24 | (uint32_t)(v[0] / a + 0.5f) << 16 | (uint32_t)(v[1] / a + 0.5f) << 8 | (uint32_t)(v[2] / a + 0.5f);
        }
    }
    free(weights); free(row); free(across); free(first); free(count);
    return out;
}

static void *ui_pic_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&ui_pic_lock);
    for (;;) {
        while (!ui_pic_queue) pthread_cond_wait(&ui_pic_wake, &ui_pic_lock);
        UiPic *p = ui_pic_queue;
        ui_pic_queue = p->queue;
        p->state = PIC_BUSY;
        pthread_mutex_unlock(&ui_pic_lock);
        UiBitmap b;
        SDL_Rect r = ui_fitted(p, p->img->w, p->img->h);
        bool ok = ui_decode(p->path, &b, r.w, r.h);
        if (ok) {
            ui_turn(&b);
            p->pixels = ui_scale_pic(p, &b);
            free(b.rgba);
        } else fprintf(stderr, "unui: cannot show %s: %s\n", p->path, b.error);
        pthread_mutex_lock(&ui_pic_lock);
        p->state = ok ? PIC_DONE : PIC_FAILED;
        SDL_Event wake = {.type = SDL_EVENT_USER};
        SDL_PushEvent(&wake);
    }
    return NULL;
}

static UiImage *ui_image(const char *src) {
    USb sb = {0};
    const char *slash = strrchr(ui->layout_path, '/');
    if (*src != '/' && slash) sb_putn(&sb, ui->layout_path, (size_t)(slash + 1 - ui->layout_path));
    sb_puts(&sb, src);
    int64_t mtime = ui_mtime(sb.buf);
    UiImage **bucket = &ui_images[ui_hash(1469598103934665603ull, sb.buf, sb.len) % 1024], *im = *bucket;
    while (im && strcmp(im->path, sb.buf)) im = im->next;
    if (im && im->mtime == mtime) { free(sb.buf); return im; }
    im = u_xalloc(sizeof *im);
    *im = (UiImage){.next = *bucket, .path = strdup(sb.buf), .mtime = mtime};
    *bucket = im;
    UiBitmap b;
    if (ui_decode(sb.buf, &b, 0, 0)) { im->w = b.turn > 4 ? b.h : b.w; im->h = b.turn > 4 ? b.w : b.h; }
    else fprintf(stderr, "unui: cannot show %s: %s\n", src, b.error);
    free(sb.buf);
    return im;
}

/* takes over what the thread finished. returns whether there's something new to draw */
static bool ui_pics_take(void) {
    bool any = false;
    pthread_mutex_lock(&ui_pic_lock);
    for (UiPic *p = ui_pics; p; p = p->next) {
        if (p->state != PIC_DONE) continue;
        p->tex = ui_texture(p->w, p->h);
        if (p->tex) {
            SDL_UpdateTexture(p->tex, NULL, p->pixels, p->w * 4);
            SDL_SetTextureBlendMode(p->tex, SDL_BLENDMODE_BLEND);
        }
        free(p->pixels);
        p->pixels = NULL;
        p->state = p->tex ? PIC_READY : PIC_FAILED;
        any = true;
    }
    pthread_mutex_unlock(&ui_pic_lock);
    return any;
}

static UiPic *ui_pic_drop(UiPic *p) {
    UiPic **link = &p->img->pics, *next = p->next;
    while (*link != p) link = &(*link)->sibling;
    *link = p->sibling;
    if (p->tex) SDL_DestroyTexture(p->tex);
    free(p);
    return next;
}

/* after a frame: asks for the images it was missing and forgets the ones it doesn't need */
static void ui_pics_update(void) {
    static bool started = false;
    size_t bytes = 0;
    pthread_mutex_lock(&ui_pic_lock);
    ui_pic_queue = NULL;
    UiPic **tail = &ui_pic_queue;
    for (UiPic **at = &ui_pics, *p; (p = *at);) {
        if (p->state == PIC_READY) bytes += (size_t)p->w * (size_t)p->h * 4;
        if (p->state == PIC_NEW && p->seen != ui_drawn) { *at = ui_pic_drop(p); continue; }
        at = &p->next;
        if (p->state != PIC_NEW) continue;
        p->queue = NULL;
        *tail = p;
        tail = &p->queue;
    }
    while (bytes > UI_PIC_BYTES) {
        UiPic **oldest = NULL;
        for (UiPic **p = &ui_pics; *p; p = &(*p)->next)
            if ((*p)->state == PIC_READY && (*p)->seen != ui_drawn && (!oldest || (*p)->seen < (*oldest)->seen)) oldest = p;
        if (!oldest) break;
        bytes -= (size_t)(*oldest)->w * (size_t)(*oldest)->h * 4;
        *oldest = ui_pic_drop(*oldest);
    }
    bool wanted = ui_pic_queue != NULL;
    if (wanted) pthread_cond_signal(&ui_pic_wake);
    pthread_mutex_unlock(&ui_pic_lock);
    if (!wanted || started) return;
    pthread_t th;
    if (pthread_create(&th, NULL, ui_pic_thread, NULL)) u_panic("cannot start a thread for images");
    pthread_detach(th);
    started = true;
}

static bool ui_pics_waiting(void) {
    bool any = false;
    pthread_mutex_lock(&ui_pic_lock);
    for (UiPic *p = ui_pics; p; p = p->next) any |= p->seen == ui_drawn && p->state < PIC_READY;
    pthread_mutex_unlock(&ui_pic_lock);
    return any;
}

static UiEl *ui_append(UiEl *parent, const char *tag) {
    UiEl *e = ui_new(&ui->frame_mem, sizeof *e);
    e->tag = tag;
    e->parent = parent;
    if (parent) {
        e->prev = parent->last;
        if (parent->last) parent->last->next = e;
        else parent->first = e;
        parent->last = e;
    }
    return e;
}

static void ui_build(UiEl *parent, const UiTpl *t, UiEnv *env);
static UiKeep *ui_keep(uint64_t key, bool make);

/* the rows of a u-virtual list that are in view at a scroll position, plus extra
 * lines on both sides. at least one line, there has to be something to measure */
static void ui_rows(const UiKeep *k, int n, float scroll, int extra, int *from, int *to) {
    *from = 0;
    *to = k->probe > 64 ? k->probe : 64;
    if (k->pitch > 0) {
        float lines = (float)((n + k->cols - 1) / k->cols);
        float first = fminf(fmaxf(0, floorf((scroll - k->top) / k->pitch)), lines - 1);
        float last = fminf(fmaxf(first + 1, ceilf((scroll + k->view - k->top) / k->pitch)), lines);
        *from = (int)fmaxf(0, first - (float)extra) * k->cols;
        *to = (int)fminf(lines, last + (float)extra) * k->cols;
    }
    if (*to > n) *to = n;
}

/* an empty box as high as rows that weren't built, with their margins.
 * shortcut: positions are floats, so rows get shaky past some 10 million pixels */
static void ui_room(UiEl *parent, const UiKeep *k, int row, int rows) {
    if (!rows || k->pitch <= 0) return;
    UiEl *e = ui_append(parent, NULL);
    e->rows = k;
    e->row = row;
    e->nrows = rows;
    e->room = fmaxf(0, (float)((rows + k->cols - 1) / k->cols - 1) * k->pitch + k->rowh);
}

static void ui_build_one(UiEl *parent, const UiTpl *t, UiEnv *env, uint64_t key) {
    UiEl *e = ui_append(parent, t->tag);
    e->tpl = t;
    e->env = env;
    e->key = key;
    if (!t->tag) { e->text = ui_text(t->src, t->text, env); return; }
    e->id = ui_text(t->src, t->id, env);
    e->cls = ui_text(t->src, t->cls, env);
    e->inl = ui_text(t->src, t->style, env);
    if (t->disabled) e->state |= UI_DISABLED;
    if (t->autofocus && !ui->wants_focus) ui->wants_focus = e;
    if (!strcmp(t->tag, "input")) {
        e->text = ui_text(t->src, t->placeholder, env);
        if (t->model) {
            UiPart part = {.x = t->model};
            e->value = ui_text(t->src, &part, env);
        } else e->value = "";
    }
    if (t->source) {
        const char *src = ui_text(t->src, t->source, env);
        UiImage *im = *src ? ui_image(src) : NULL;
        if (im && im->w) e->img = im;
        else if (t->alt) ui_append(e, NULL)->text = ui_text(t->src, t->alt, env);
        for (int i = 0; i < 2; i++) {
            const char *v = ui_text(t->src, t->size[i], env);
            if (v && !ui_length(v, UI_NUM, &e->size[i])) ui_fail(t->src, t->size_at[i], "%s is a number of pixels, not \"%s\"", i ? "height" : "width", v);
            if (v) e->size[i].unit = L_PX;
        }
    }
    ui_build(e, t->first, env);
}

static void ui_build(UiEl *parent, const UiTpl *t, UiEnv *env) {
    bool taken = false;
    for (; t; t = t->next) {
        UiSrc *src = t->src;
        if (t->branch == 1) taken = false;
        if (t->branch) {
            if (taken || (t->cond && !u_truthy(ui_eval(src, t->cond, env)))) continue;
            taken = true;
        }
        uint64_t key = ui_hash(parent->key, &t->order, sizeof t->order);
        if (!t->list) { ui_build_one(parent, t, env, key); continue; }
        UValue v = ui_eval(src, t->list, env);
        UArr *a, *b = NULL;
        ui_loc(src, t->list->at);
        if (v.tag == U_ARR) a = v.as.a; /* no copy, it may be long */
        else u_iter(v, t->var2 ? 2 : 1, &a, &b);
        u_arr_push(ui_held.as.a, uv_arrv(a));
        if (b) u_arr_push(ui_held.as.a, uv_arrv(b));
        size_t from = 0, to = a->len;
        UiList *list = NULL;
        if (a->len) {
            list = ui_new(&ui->frame_mem, sizeof *list);
            *list = (UiList){ui->lists, t, parent, NULL, NULL, 0, (int)a->len, (int)a->len};
            ui->lists = list;
        }
        if (list && t->virtual) {
            list->keep = ui_keep(key, true);
            const UiKeep *s = ui_keep(list->keep->scroller, false);
            ui_rows(list->keep, list->n, s ? s->scroll : 0, 1, &list->from, &list->to);
            if (ui->copying) {
                /* every row that's selected */
                int a = ui->sel[0].list == key ? ui->sel[0].row : -1, b = ui->sel[1].list == key ? ui->sel[1].row : -1;
                bool both = a >= 0 && b >= 0 && a < list->n && b < list->n;
                list->from = both ? (a < b ? a : b) : 0;
                list->to = both ? (a < b ? b : a) + 1 : list->n;
            }
            from = (size_t)list->from;
            to = (size_t)list->to;
            ui_room(parent, list->keep, 0, list->from);
        }
        for (size_t i = from; i < to; i++) {
            UiEnv *inner = ui_new(&ui->frame_mem, sizeof *inner);
            *inner = (UiEnv){env, t->var1, t->var2 && !b ? uv_int((int64_t)i) : a->items[i]};
            if (t->var2) {
                UiEnv *second = ui_new(&ui->frame_mem, sizeof *second);
                *second = (UiEnv){inner, t->var2, b ? b->items[i] : a->items[i]};
                inner = second;
            }
            uint64_t k = ui_hash(key, &i, sizeof i);
            if (t->key) {
                USb sb = {0};
                u_inspect_to(&sb, ui_eval(src, t->key, inner));
                k = ui_hash(key, sb.buf ? sb.buf : "", sb.len);
                free(sb.buf);
            }
            ui_build_one(parent, t, inner, k);
            if (list && i == from) list->first = parent->last;
        }
        if (list && list->keep) ui_room(parent, list->keep, list->to, list->n - list->to);
    }
}

/* style */

static bool ui_has_class(const char *list, const char *name) {
    size_t n = strlen(name);
    for (const char *p = list; p && *p;) {
        while (ui_space(*p)) p++;
        size_t len = strcspn(p, " \t\r\n\f");
        if (len == n && !memcmp(p, name, n)) return true;
        p += len;
    }
    return false;
}

static bool ui_matches(const UiEl *e, const UiCompound *c) {
    if (!e || !e->tag || (c->tag && c->tag != e->tag) || (c->id && (!e->id || strcmp(c->id, e->id)))) return false;
    for (int i = 0; i < 4 && c->cls[i]; i++) if (!ui_has_class(e->cls, c->cls[i])) return false;
    if ((c->pseudo & (UI_HOVER | UI_FOCUS | UI_ACTIVE | UI_DISABLED)) & ~e->state) return false;
    if ((c->pseudo & UI_ROOT) && e->parent) return false;
    const UiEl *s = e->prev;
    if (c->pseudo & UI_FIRST) { while (s && !s->tag && !s->rows) s = s->prev; if (s) return false; }
    s = e->next;
    if (c->pseudo & UI_LAST) { while (s && !s->tag && !s->rows) s = s->next; if (s) return false; }
    if (!c->left) return true;
    if (c->child) return ui_matches(e->parent, c->left);
    for (const UiEl *p = e->parent; p; p = p->parent) if (ui_matches(p, c->left)) return true;
    return false;
}

static void ui_inherit(UiStyle *st, const UiStyle *parent) {
    memset(st, 0, sizeof *st);
    if (parent) {
        st->color = parent->color; st->size = parent->size; st->weight = parent->weight; st->talign = parent->talign;
        st->decor = parent->decor; st->list = parent->list; st->cursor = parent->cursor; st->select = parent->select; st->family = parent->family; st->line = parent->line;
    } else {
        st->color = 0xff; st->size = 16; st->weight = 400; st->talign = K_LEFT; st->decor = K_NONE; st->list = K_DISC;
        st->cursor = st->select = K_AUTO; st->family = "serif"; st->line.unit = L_AUTO;
    }
    st->display = K_INLINE; st->dir = K_ROW; st->wrap = K_NOWRAP; st->justify = K_START; st->align = K_STRETCH; st->self = K_AUTO;
    st->ox = st->oy = K_VISIBLE; st->sizing = K_CONTENT; st->shrink = 1;
    st->basis.unit = st->w.unit = st->h.unit = st->minw.unit = st->minh.unit = L_AUTO;
    /* border widths start at 3px in CSS but count as 0 until there's a style */
    for (int i = 0; i < 4; i++) { st->bstyle[i] = K_NONE; st->margin[i].unit = st->pad[i].unit = L_PX; }
    st->radius.unit = L_PX;
    st->pos = K_STATIC;
    st->fit = K_FILL;
    st->content = K_STRETCH;
    for (int i = 0; i < 4; i++) st->inset[i].unit = L_AUTO;
}

static UiLen ui_abs(UiLen l, float em) {
    switch (l.unit) {
    case L_EM: return (UiLen){L_PX, l.v * em};
    case L_REM: return (UiLen){L_PX, l.v * (ui->root->st.size ? ui->root->st.size : 16)};
    case L_VW: return (UiLen){L_PX, l.v * ui->vw / 100};
    case L_VH: return (UiLen){L_PX, l.v * ui->vh / 100};
    default: return l;
    }
}

static void ui_apply(UiStyle *st, const UiStyle *parent, const UiDecl *d) {
    bool inherit = d->kw == K_INHERIT && parent;
    UiLen l = d->kw == K_AUTO ? (UiLen){L_AUTO, 0} : d->kw == K_NONE ? (UiLen){L_NONE, 0} : ui_abs(d->len, st->size);
    int p = (int)d->prop;
    if (p >= P_MARGIN && p <= P_MARGIN_END) { st->margin[p - P_MARGIN] = l; return; }
    if (p >= P_PADDING && p <= P_PADDING_END) { st->pad[p - P_PADDING] = l; return; }
    if (p >= P_BWIDTH && p <= P_BWIDTH_END) { st->bw[p - P_BWIDTH] = l.v; return; }
    if (p >= P_BSTYLE && p <= P_BSTYLE_END) { st->bstyle[p - P_BSTYLE] = d->kw; return; }
    if (p >= P_BCOLOR && p <= P_BCOLOR_END) { st->bcolor[p - P_BCOLOR] = d->color; st->bcolor_set[p - P_BCOLOR] = true; return; }
    if (p >= P_INSET && p <= P_INSET_END) { st->inset[p - P_INSET] = l; return; }
    switch (d->prop) {
    case P_POSITION: st->pos = d->kw; break;
    case P_FIT: st->fit = d->kw; break;
    case P_CONTENT: st->content = d->kw; break;
    case P_ZINDEX: st->z = (int)l.v; st->z_set = d->kw != K_AUTO; break;
    case P_DISPLAY: st->display = d->kw; break;
    case P_DIRECTION: st->dir = d->kw; break;
    case P_WRAP: st->wrap = d->kw; break;
    case P_JUSTIFY: st->justify = d->kw; break;
    case P_ALIGN: st->align = d->kw; break;
    case P_SELF: st->self = d->kw; break;
    case P_ROWGAP: st->rowgap = l.v; break;
    case P_COLGAP: st->colgap = l.v; break;
    case P_GROW: st->grow = l.v; break;
    case P_SHRINK: st->shrink = l.v; break;
    case P_BASIS: st->basis = l; break;
    case P_WIDTH: st->w = l; break;
    case P_HEIGHT: st->h = l; break;
    case P_MINW: st->minw = l; break;
    case P_MINH: st->minh = l; break;
    case P_MAXW: st->maxw = l; break;
    case P_MAXH: st->maxh = l; break;
    case P_RADIUS: st->radius = l; break;
    case P_BG: st->bg = d->color; break;
    case P_COLOR: st->color = inherit ? parent->color : d->color; break;
    case P_WEIGHT: st->weight = inherit ? parent->weight : (int)l.v; break;
    case P_FAMILY: st->family = inherit ? parent->family : d->text; break;
    case P_LINE: st->line = inherit ? parent->line : l.unit == L_PCT ? (UiLen){L_PX, l.v * st->size / 100} : l; break;
    case P_TALIGN: st->talign = d->kw; break;
    case P_DECOR: st->decor = d->kw; break;
    case P_OX: st->ox = d->kw; break;
    case P_OY: st->oy = d->kw; break;
    case P_SIZING: st->sizing = d->kw; break;
    case P_CURSOR: st->cursor = d->kw; break;
    case P_SELECT: if (d->kw != K_AUTO) st->select = d->kw; break; /* auto is what the parent has */
    case P_LIST: st->list = d->kw; break;
    default: break;
    }
}

static void ui_subst(USb *sb, const char *text, const UiVar *vars, const UiDecl *d, int depth) {
    if (depth > 16) ui_fail(d->src, d->at, "var() refers to itself");
    const char *p;
    while ((p = strstr(text, "var("))) {
        sb_putn(sb, text, (size_t)(p - text));
        p += 4;
        const char *end = p, *comma = NULL;
        for (int open = 1; *end; end++) {
            if (*end == '(') open++;
            else if (*end == ')' && !--open) break;
            else if (*end == ',' && open == 1 && !comma) comma = end;
        }
        if (!*end) ui_fail(d->src, d->at, "var( is never closed");
        while (*p == ' ') p++;
        size_t n = (size_t)((comma ? comma : end) - p);
        while (n && p[n - 1] == ' ') n--;
        const UiVar *v = vars;
        while (v && (strlen(v->name) != n || memcmp(v->name, p, n))) v = v->next;
        if (v) ui_subst(sb, v->text, vars, d, depth + 1);
        else if (comma) {
            comma++;
            while (*comma == ' ') comma++;
            char *rest = ui_strn(&ui->frame_mem, comma, (size_t)(end - comma));
            ui_subst(sb, rest, vars, d, depth + 1);
        } else ui_fail(d->src, d->at, "%.*s is not defined", (int)n, p);
        text = end + 1;
    }
    sb_puts(sb, text);
}

#define UI_MAX_DECLS 512
typedef struct { const UiDecl *list[UI_MAX_DECLS]; int n; } UiMatched;

static void ui_collect(UiMatched *m, const UiDecl *d) {
    for (; d && m->n < UI_MAX_DECLS; d = d->next) m->list[m->n++] = d;
}

static void ui_style(UiEl *e) {
    const UiStyle *parent = e->parent ? &e->parent->st : NULL;
    ui_inherit(&e->st, parent);
    e->vars = e->parent ? e->parent->vars : NULL;
    if (e->tag) {
        UiArena *mem = &ui->frame_mem;
        UiMatched m, full;
        m.n = full.n = 0;
        for (const UiRule *r = ui->rules; r; r = r->next) if (ui_matches(e, r->sel)) ui_collect(&m, r->decls);
        if (e->inl) {
            UiSrc *src = ui_new(mem, sizeof *src);
            *src = (UiSrc){"style attribute", e->inl, e->inl + strlen(e->inl)};
            UiParse p = {src, src->buf, src->end, mem};
            ui_collect(&m, ui_declarations(&p));
        }
        for (int i = 0; i < m.n; i++) {
            if (m.list[i]->prop != P_VAR) continue;
            UiVar *v = ui_new(mem, sizeof *v);
            *v = (UiVar){e->vars, m.list[i]->name, m.list[i]->text};
            e->vars = v;
        }
        for (int i = 0; i < m.n && full.n < UI_MAX_DECLS; i++) {
            const UiDecl *d = m.list[i];
            if (d->prop == P_VAR) continue;
            if (d->prop != P_RAW) { full.list[full.n++] = d; continue; }
            USb sb = {0};
            ui_subst(&sb, d->text, e->vars, d, 0);
            char *text = ui_strn(mem, sb.buf, sb.len);
            free(sb.buf);
            UiDecl *first = NULL;
            UiDecls out = {mem, d->src, d->at, &first, NULL};
            ui_declare(&out, d->name, text);
            ui_collect(&full, first);
        }
        /* em depends on the font size, so that one goes first */
        for (int i = 0; i < full.n; i++) {
            const UiDecl *d = full.list[i];
            if (d->prop != P_SIZE) continue;
            float base = parent ? parent->size : 16;
            UiLen l = ui_abs(d->len, base);
            e->st.size = d->kw == K_INHERIT ? base : l.unit == L_PCT ? l.v * base / 100 : l.v;
        }
        for (int i = 0; i < 4; i++) e->st.bw[i] = 3;
        if (e->size[0].unit) e->st.w = e->size[0];
        if (e->size[1].unit) e->st.h = e->size[1];
        for (int i = 0; i < full.n; i++) ui_apply(&e->st, parent, full.list[i]);
        if (!strcmp(e->tag, "br")) e->st.display = K_INLINE;
        if (!strcmp(e->tag, "img")) {
            if (e->st.display == K_INLINE && (e->img || e->st.w.unit != L_AUTO || e->st.h.unit != L_AUTO)) e->st.display = K_INLINE_BLOCK;
            if (e->st.display == K_FLEX) e->st.display = K_BLOCK;
        }
    }
    UiStyle *st = &e->st;
    if (e->rows) {
        st->display = K_BLOCK;
        st->shrink = 0;
        st->h = (UiLen){L_PX, e->room};
        st->margin[0].v = e->rows->mt;
        st->margin[2].v = e->rows->mb;
        if (parent->display == K_FLEX && parent->dir == K_ROW) st->w = (UiLen){L_PCT, 100};
    }
    for (int i = 0; i < 4; i++) {
        if (st->bstyle[i] == K_NONE) st->bw[i] = 0;
        if (!st->bcolor_set[i]) st->bcolor[i] = st->color;
    }
    if ((st->pos == K_ABSOLUTE || st->pos == K_FIXED) && (st->display == K_INLINE || st->display == K_INLINE_BLOCK)) {
        e->inline_flow = true;
        st->display = K_BLOCK;
    }
    if (st->pos != K_STATIC || st->z_set) ui->lifted = true;
    if (st->ox != K_VISIBLE && st->oy == K_VISIBLE) st->oy = K_AUTO;
    if (st->oy != K_VISIBLE && st->ox == K_VISIBLE) st->ox = K_AUTO;
    for (UiEl *c = e->first; c; c = c->next) ui_style(c);
}

/* layout */

static bool ui_is(const UiEl *e, const char *tag) { return e->tag && !strcmp(e->tag, tag); }
static bool ui_inline_level(const UiEl *e) { return e->st.display == K_INLINE || e->st.display == K_INLINE_BLOCK; }
static bool ui_out(const UiEl *e) { return e->st.pos == K_ABSOLUTE || e->st.pos == K_FIXED; }
static bool ui_flows(const UiEl *e) { return e->st.display != K_NONE && !ui_out(e); }
static bool ui_blank(const UiEl *e) { return !e->tag && e->text && !e->text[strspn(e->text, " \t\r\n\f")]; }

/* moves runs of inline children into anonymous blocks where blocks or flex items need them */
static void ui_fixup(UiEl *e) {
    bool flex = e->st.display == K_FLEX, blocks = flex;
    for (UiEl *c = e->first; c; c = c->next) {
        if (c->tag && c->st.display != K_NONE) ui_fixup(c);
        if (ui_flows(c) && !ui_inline_level(c)) blocks = true;
    }
    if (e->st.display == K_INLINE && blocks) e->st.display = K_INLINE_BLOCK;
    if (!blocks) { e->lines = true; return; }
    for (UiEl *c = e->first, *next; c; c = next) {
        next = c->next;
        if (!ui_flows(c)) continue;
        if (flex && c->tag) {
            if (c->st.display == K_INLINE || c->st.display == K_INLINE_BLOCK) c->st.display = K_BLOCK;
            continue;
        }
        if (!ui_inline_level(c)) continue;
        UiEl *stop = c;
        bool blank = true;
        while (stop && (ui_inline_level(stop) || ui_out(stop)) && !(flex && stop->tag)) { blank &= ui_out(stop) || ui_blank(stop); stop = stop->next; }
        if (blank) {
            for (; c != stop; c = c->next) if (!ui_out(c)) c->st.display = K_NONE;
            next = stop;
            continue;
        }
        UiEl *box = ui_new(&ui->frame_mem, sizeof *box);
        ui_inherit(&box->st, &e->st);
        box->st.display = K_BLOCK;
        box->lines = true;
        box->parent = e;
        box->prev = c->prev;
        box->next = stop;
        box->first = c;
        box->last = stop ? stop->prev : e->last;
        if (c->prev) c->prev->next = box; else e->first = box;
        if (stop) stop->prev = box; else e->last = box;
        c->prev = NULL;
        box->last->next = NULL;
        for (; c; c = c->next) c->parent = box;
        next = stop;
    }
}

static float ui_px(UiLen l, float base, float otherwise) {
    return l.unit == L_PX ? l.v : l.unit == L_PCT && base >= 0 ? l.v * base / 100 : otherwise;
}
static float ui_hedge(const UiEl *e) { return e->pad[1] + e->pad[3] + e->st.bw[1] + e->st.bw[3]; }
static float ui_vedge(const UiEl *e) { return e->pad[0] + e->pad[2] + e->st.bw[0] + e->st.bw[2]; }

static void ui_edges(UiEl *e, float cbw) {
    for (int i = 0; i < 4; i++) {
        e->mar[i] = ui_px(e->st.margin[i], cbw, 0);
        e->pad[i] = ui_px(e->st.pad[i], cbw, 0);
    }
}

/* a width or height property as a border box size, -1 when it's auto */
static float ui_size(const UiEl *e, UiLen l, float base, bool vertical) {
    float v = ui_px(l, base, -1);
    if (v < 0) return -1;
    float edge = vertical ? ui_vedge(e) : ui_hedge(e);
    return e->st.sizing == K_BORDER ? fmaxf(v, edge) : v + edge;
}

static float ui_clamp(const UiEl *e, float v, float base, bool vertical) {
    float lo = ui_size(e, vertical ? e->st.minh : e->st.minw, base, vertical), hi = ui_size(e, vertical ? e->st.maxh : e->st.maxw, base, vertical);
    if (hi >= 0 && v > hi) v = hi;
    if (lo >= 0 && v < lo) v = lo;
    return fmaxf(v, vertical ? ui_vedge(e) : ui_hedge(e));
}

/* the border box of an image, for the sides that aren't given (-1). an auto
 * side follows the other one, CSS 2.1 10.4 says how both fit min and max */
static void ui_image_size(const UiEl *e, float cbw, float cbh, float *w, float *h) {
    float iw = (float)e->img->w, ih = (float)e->img->h, eh = ui_hedge(e), ev = ui_vedge(e);
    if (*w < 0 && (*w = ui_size(e, e->st.w, cbw, false)) >= 0) *w = ui_clamp(e, *w, cbw, false);
    if (*h < 0 && (*h = ui_size(e, e->st.h, cbh, true)) >= 0) *h = ui_clamp(e, *h, cbh, true);
    if (*w >= 0 && *h >= 0) return;
    if (*w >= 0) { *h = ui_clamp(e, (*w - eh) * ih / iw + ev, cbh, true); return; }
    if (*h >= 0) { *w = ui_clamp(e, (*h - ev) * iw / ih + eh, cbw, false); return; }
    float sw = (ui_clamp(e, iw + eh, cbw, false) - eh) / iw, sh = (ui_clamp(e, ih + ev, cbh, true) - ev) / ih;
    if ((sw < 1 && sh <= 1) || (sh < 1 && sw <= 1)) sw = sh = fminf(sw, sh);
    else if (sw >= 1 && sh >= 1) sw = sh = fmaxf(sw, sh);
    *w = ui_clamp(e, iw * sw + eh, cbw, false);
    *h = ui_clamp(e, ih * sh + ev, cbh, true);
}

static void ui_layout(UiEl *e, float cbw, float cbh, float fw, float fh);
static void ui_intrinsic(UiEl *e);

typedef struct { UiItem *v; int n, cap; bool space; float width; bool brk; } UiItems;

static UiItem *ui_item(UiItems *o, UiItemKind kind, UiEl *el) {
    if (o->n == o->cap) {
        o->cap = o->cap ? o->cap * 2 : 32;
        o->v = u_xrealloc(o->v, (size_t)o->cap * sizeof(UiItem));
    }
    UiItem *it = &o->v[o->n++];
    *it = (UiItem){.kind = kind, .el = el};
    if (kind != I_CLOSE && kind != I_BREAK && kind != I_OUT && (o->space || o->brk || kind == I_ATOM)) {
        it->brk = true;
        it->space = o->space ? o->width : 0;
        o->space = o->brk = false;
    }
    return it;
}

static void ui_gather(UiItems *o, UiEl *e) {
    for (UiEl *c = e->first; c; c = c->next) {
        if (c->st.display == K_NONE) continue;
        if (ui_out(c)) {
            /* takes no room, so it keeps the space before the next word pending */
            bool space = o->space, brk = o->brk;
            o->space = o->brk = false;
            ui_item(o, I_OUT, c);
            o->space = space;
            o->brk = brk;
        } else if (!c->tag) {
            for (const char *s = c->text; *s;) {
                if (ui_space(*s)) {
                    if (!o->space) { o->space = true; o->width = ui_width(&c->st, " ", 1); }
                    s++;
                    continue;
                }
                const char *w = s;
                while (*s && !ui_space(*s) && !(s > w && s[-1] == '-' && ui_alpha(*s) && s - w > 1)) s++;
                UiItem *it = ui_item(o, I_WORD, c);
                it->s = w;
                it->n = (int)(s - w);
                it->w = ui_width(&c->st, w, it->n);
                if (*s && !ui_space(*s)) o->brk = true;
            }
        } else if (ui_is(c, "br")) {
            ui_item(o, I_BREAK, c);
            o->space = false;
        } else if (c->st.display == K_INLINE) {
            ui_edges(c, 0);
            ui_item(o, I_OPEN, c)->w = c->mar[3] + c->st.bw[3] + c->pad[3];
            ui_gather(o, c);
            ui_item(o, I_CLOSE, c)->w = c->mar[1] + c->st.bw[1] + c->pad[1];
        } else {
            ui_intrinsic(c);
            ui_item(o, I_ATOM, c);
            o->brk = true;
        }
    }
}

static void ui_items(UiEl *e) {
    if (e->gathered) return;
    e->gathered = true;
    UiItems o = {0};
    ui_gather(&o, e);
    e->items = ui_new(&ui->frame_mem, (size_t)(o.n ? o.n : 1) * sizeof(UiItem));
    if (o.n) memcpy(e->items, o.v, (size_t)o.n * sizeof(UiItem));
    e->nitems = o.n;
    free(o.v);
}

/* min-content and max-content width of the border box */
static void ui_intrinsic(UiEl *e) {
    if (e->imax > 0) return;
    ui_edges(e, 0);
    if (e->img) {
        float w = -1, h = -1, edge = ui_hedge(e);
        UiLen set = e->st.w;
        ui_image_size(e, -1, -1, &w, &h);
        e->imax = fmaxf(w, 0.001f);
        /* a width in percent lets it shrink to nothing */
        e->imin = set.unit == L_PCT || e->st.maxw.unit == L_PCT ? edge : e->imax;
        e->st.w.unit = L_AUTO;
        w = h = -1;
        ui_image_size(e, -1, -1, &w, &h);
        e->st.w = set;
        e->cmin = w;
        return;
    }
    float lo = 0, hi = 0;
    if (ui_is(e, "input")) lo = hi = ui_width(&e->st, "0", 1) * 20;
    else if (e->lines) {
        ui_items(e);
        float line = 0, part = 0;
        for (int i = 0; i < e->nitems; i++) {
            UiItem *it = &e->items[i];
            float w = it->w, m = w;
            if (it->kind == I_OUT) continue;
            if (it->kind == I_BREAK) { hi = fmaxf(hi, line); line = part = 0; continue; }
            if (it->kind == I_ATOM) { float mar = it->el->mar[1] + it->el->mar[3]; w = it->el->imax + mar; m = it->el->imin + mar; }
            line += (line > 0 ? it->space : 0) + w;
            part = it->brk ? m : part + m;
            lo = fmaxf(lo, part);
        }
        hi = fmaxf(hi, line);
    } else {
        bool row = e->st.display == K_FLEX && e->st.dir == K_ROW;
        int n = 0;
        for (UiEl *c = e->first; c; c = c->next) {
            if (!ui_flows(c)) continue;
            ui_intrinsic(c);
            float mar = c->mar[1] + c->mar[3];
            float gap = n++ ? e->st.colgap : 0;
            hi = row ? hi + gap + c->imax + mar : fmaxf(hi, c->imax + mar);
            lo = row && e->st.wrap == K_NOWRAP ? lo + gap + c->imin + mar : fmaxf(lo, c->imin + mar);
        }
    }
    float w = ui_size(e, e->st.w.unit == L_PX ? e->st.w : (UiLen){L_AUTO, 0}, -1, false), edge = ui_hedge(e);
    e->cmin = lo + edge;
    e->imin = ui_clamp(e, w >= 0 ? w : lo + edge, -1, false);
    e->imax = fmaxf(ui_clamp(e, w >= 0 ? w : hi + edge, -1, false), 0.001f);
}

static float ui_fit(UiEl *e, float avail) {
    ui_intrinsic(e);
    return fminf(fmaxf(e->imin, avail), e->imax);
}

/* width of a box that shrinks to its content: inline-block, flex cross size */
static float ui_shrink_width(UiEl *e, float cbw) {
    ui_intrinsic(e);
    ui_edges(e, cbw);
    float w = ui_size(e, e->st.w, cbw, false);
    return ui_clamp(e, w >= 0 ? w : ui_fit(e, cbw - e->mar[1] - e->mar[3]), cbw, false);
}

static float ui_baseline(const UiEl *e) { return e->base >= 0 && e->st.oy == K_VISIBLE ? e->base : e->h + e->mar[2]; }

static void ui_frag(UiEl *box, UiEl *el, float x0, float x1, float base) {
    float asc, desc, above, below;
    ui_metrics(&el->st, &asc, &desc, &above, &below);
    UiFrag f = {el, x0, base - asc - el->pad[0] - el->st.bw[0], x1 - x0, asc + desc + ui_vedge(el)};
    if (!el->laid) { el->x = f.x; el->y = f.y; el->w = f.w; el->h = f.h; el->laid = true; }
    box->frags[box->nfrags++] = f;
}

/* lines of text and inline boxes. returns the content height */
static float ui_lines(UiEl *e, float cw, float ch) {
    ui_items(e);
    float left = e->pad[3] + e->st.bw[3], y = e->pad[0] + e->st.bw[0], top = y;
    float asc, desc, above0, below0;
    ui_metrics(&e->st, &asc, &desc, &above0, &below0);
    UiEl *open[16];
    float from[16];
    int depth = 0, opens = 0;
    for (int i = 0; i < e->nitems; i++) {
        UiItem *it = &e->items[i];
        opens += it->kind == I_OPEN;
        if (it->kind != I_ATOM) continue;
        float w = -1, h = -1;
        if (it->el->img) { ui_edges(it->el, cw); ui_image_size(it->el, cw, ch, &w, &h); }
        else w = ui_shrink_width(it->el, cw);
        ui_layout(it->el, cw, ch, w, h);
        it->w = it->el->w + it->el->mar[1] + it->el->mar[3];
    }
    e->nfrags = 0;
    if (opens) e->frags = ui_new(&ui->frame_mem, (size_t)(opens * (e->nitems + 1)) * sizeof(UiFrag));
    for (int i = 0; i < e->nitems;) {
        /* take whole unbreakable pieces while they fit */
        int start = i, real = i;
        while (real < e->nitems && e->items[real].kind == I_OUT) real++;
        float w = 0;
        bool forced = false;
        while (i < e->nitems) {
            if (e->items[i].kind == I_BREAK) { forced = true; i++; break; }
            int end = i + 1;
            float piece = (i > real ? e->items[i].space : 0) + e->items[i].w;
            while (end < e->nitems && !e->items[end].brk && e->items[end].kind != I_BREAK) piece += e->items[end++].w;
            if (i > real && w + piece > cw + 0.01f) break;
            w += piece;
            i = end;
        }
        float above = above0, below = below0;
        if (real >= i) above = below = 0; /* nothing in the flow, so no line */
        for (int k = start; k < i; k++) {
            UiItem *it = &e->items[k];
            float a, b;
            if (it->kind == I_WORD) ui_metrics(&it->el->st, &asc, &desc, &a, &b);
            else if (it->kind == I_ATOM) { a = ui_baseline(it->el) + it->el->mar[0]; b = it->el->h + it->el->mar[0] + it->el->mar[2] - a; }
            else continue;
            above = fmaxf(above, a);
            below = fmaxf(below, b);
        }
        float x = left + (e->st.talign == K_CENTER ? fmaxf(0, (cw - w) / 2) : e->st.talign == K_RIGHT ? fmaxf(0, cw - w) : 0), base = y + above;
        for (int k = 0; k < depth; k++) from[k] = x;
        for (int k = start; k < i; k++) {
            UiItem *it = &e->items[k];
            if (it->kind == I_BREAK) continue;
            if (it->kind == I_OUT) {
                memset(&it->el->flow, 0, sizeof it->el->flow);
                it->el->flow.x = it->el->inline_flow ? x : left;
                it->el->flow.y = it->el->inline_flow || k < real ? y : y + above + below;
                continue;
            }
            if (k > real) x += it->space;
            it->x = x;
            it->y = base;
            it->above = above;
            it->below = below;
            if (it->kind == I_ATOM) {
                it->el->x = x + it->el->mar[3];
                it->el->y = base - ui_baseline(it->el);
            } else if (it->kind == I_OPEN && depth < 16) { open[depth] = it->el; from[depth++] = x + it->el->mar[3]; }
            x += it->w;
            if (it->kind == I_CLOSE && depth) { depth--; ui_frag(e, open[depth], from[depth], x - it->el->mar[1], base); }
        }
        for (int k = 0; k < depth; k++) ui_frag(e, open[k], from[k], x, base);
        if (real < i) e->base = base;
        y += above + below;
        if (forced && i == e->nitems) break;
    }
    return y - top;
}

static UiMargin ui_margin(float v) { return v >= 0 ? (UiMargin){v, 0} : (UiMargin){0, v}; }
static UiMargin ui_merge(UiMargin a, UiMargin b) { return (UiMargin){fmaxf(a.pos, b.pos), fminf(a.neg, b.neg)}; }

/* stacks blocks and collapses their margins. inside means margins stay in e */
static float ui_blocks(UiEl *e, float cw, float ch, bool inside, bool fixed) {
    float left = e->pad[3] + e->st.bw[3], top = e->pad[0] + e->st.bw[0], y = top;
    bool open_top = !inside && top == 0, open_bottom = !inside && !fixed && e->pad[2] + e->st.bw[2] == 0, empty = true;
    UiMargin pending = {0, 0};
    for (UiEl *c = e->first; c; c = c->next) {
        if (c->st.display == K_NONE) continue;
        if (ui_out(c)) {
            memset(&c->flow, 0, sizeof c->flow);
            c->flow.x = left;
            c->flow.y = y + (empty && open_top ? 0 : pending.pos + pending.neg);
            continue;
        }
        ui_layout(c, cw, ch, -1, -1);
        c->x = left + c->mar[3];
        float rest = cw - c->w - c->mar[1] - c->mar[3];
        bool la = c->st.margin[3].unit == L_AUTO, ra = c->st.margin[1].unit == L_AUTO;
        if (la && rest > 0) c->x += ra ? rest / 2 : rest;
        UiMargin m = ui_merge(pending, c->mt);
        if (c->through) { c->y = y + (empty && open_top ? 0 : m.pos + m.neg); pending = ui_merge(m, c->mb); continue; }
        if (empty && open_top) e->mt = ui_merge(e->mt, m);
        else y += m.pos + m.neg;
        c->y = y;
        y += c->h;
        pending = c->mb;
        if (c->base >= 0) e->base = c->y + c->base;
        empty = false;
    }
    if (empty && open_top && open_bottom) e->mt = ui_merge(e->mt, pending);
    else if (open_bottom) e->mb = ui_merge(e->mb, pending);
    else y += pending.pos + pending.neg;
    return y - top;
}

typedef struct { UiEl *el; float base, main, lo, hi, mar; bool frozen; } UiFlexItem;
typedef struct { int start, n, autos; float size, base, used; } UiFlexLine;

/* CSS flexbox 9.7: shares free space out by grow or shrink factors */
static void ui_flex_resolve(UiFlexItem *it, int n, float space) {
    float used = 0;
    for (int i = 0; i < n; i++) {
        it[i].main = fmaxf(it[i].lo, fminf(it[i].base, it[i].hi));
        it[i].frozen = false;
        used += it[i].main + it[i].mar;
    }
    bool grow = used < space;
    for (int i = 0; i < n; i++) {
        float f = grow ? it[i].el->st.grow : it[i].el->st.shrink;
        if (f == 0 || (grow ? it[i].base > it[i].main : it[i].base < it[i].main)) it[i].frozen = true;
    }
    for (;;) {
        float free_space = space, factors = 0, scaled = 0;
        for (int i = 0; i < n; i++) {
            free_space -= it[i].mar + (it[i].frozen ? it[i].main : it[i].base);
            if (it[i].frozen) continue;
            factors += grow ? it[i].el->st.grow : it[i].el->st.shrink;
            scaled += it[i].el->st.shrink * it[i].base;
        }
        if (factors == 0) return;
        if (factors < 1) free_space *= factors;
        float violation = 0;
        for (int i = 0; i < n; i++) {
            if (it[i].frozen) continue;
            float share = grow ? it[i].el->st.grow / factors : scaled > 0 ? it[i].el->st.shrink * it[i].base / scaled : 0;
            float want = it[i].base + ((grow ? free_space > 0 : free_space < 0) ? free_space * share : 0);
            it[i].main = fmaxf(it[i].lo, fminf(want, it[i].hi));
            violation += it[i].main - want;
        }
        bool any = false;
        for (int i = 0; i < n; i++) {
            if (it[i].frozen) continue;
            float share = grow ? it[i].el->st.grow / factors : scaled > 0 ? it[i].el->st.shrink * it[i].base / scaled : 0;
            float want = it[i].base + ((grow ? free_space > 0 : free_space < 0) ? free_space * share : 0);
            float off = it[i].main - want;
            if (fabsf(violation) < 0.001f || (violation > 0 ? off > 0 : off < 0)) it[i].frozen = true;
            else any = true;
        }
        if (!any) return;
    }
}

static int ui_align_of(const UiEl *box, const UiEl *item) { return item->st.self == K_AUTO ? box->st.align : item->st.self; }

static float ui_flex(UiEl *e, float cw, float ch) {
    bool row = e->st.dir == K_ROW;
    float x0 = e->pad[3] + e->st.bw[3], y0 = e->pad[0] + e->st.bw[0];
    float gap = row ? e->st.colgap : e->st.rowgap, crossgap = row ? e->st.rowgap : e->st.colgap, space = row ? cw : ch;
    int count = 0;
    for (UiEl *c = e->first; c; c = c->next) count += ui_flows(c);
    UiFlexItem *items = ui_new(&ui->frame_mem, (size_t)(count + 1) * sizeof *items);
    int n = 0;
    for (UiEl *c = e->first; c; c = c->next) {
        if (!ui_flows(c)) continue;
        UiFlexItem *it = &items[n++];
        it->el = c;
        ui_intrinsic(c);
        ui_edges(c, cw);
        it->mar = row ? c->mar[1] + c->mar[3] : c->mar[0] + c->mar[2];
        float size = ui_size(c, row ? c->st.w : c->st.h, space, !row), content;
        if (row && c->img) {
            /* a height that's known, or stretched to, decides the width */
            float h = -1;
            content = -1;
            if (ch >= 0 && c->st.h.unit == L_AUTO && e->st.wrap == K_NOWRAP && ui_align_of(e, c) == K_STRETCH && c->st.margin[0].unit != L_AUTO && c->st.margin[2].unit != L_AUTO)
                h = ui_clamp(c, ch - c->mar[0] - c->mar[2], ch, true);
            UiLen set = c->st.w;
            c->st.w.unit = L_AUTO;
            ui_image_size(c, cw, ch, &content, &h);
            c->st.w = set;
            c->cmin = content;
        } else if (row) content = c->imax;
        else {
            float w = ui_size(c, c->st.w, cw, false);
            bool stretch = ui_align_of(e, c) == K_STRETCH && w < 0 && c->st.margin[1].unit != L_AUTO && c->st.margin[3].unit != L_AUTO;
            w = stretch ? ui_clamp(c, cw - c->mar[1] - c->mar[3], cw, false) : ui_shrink_width(c, cw);
            ui_layout(c, cw, -1, w, -1);
            content = c->h;
        }
        float basis = c->st.basis.unit == L_PCT && space < 0 ? -1 : ui_size(c, c->st.basis, space, !row);
        it->base = basis >= 0 ? basis : size >= 0 ? size : content;
        float lo = ui_size(c, row ? c->st.minw : c->st.minh, space, !row), hi = ui_size(c, row ? c->st.maxw : c->st.maxh, space, !row);
        it->hi = hi >= 0 ? hi : 1e9f;
        if (lo < 0 && (row ? c->st.ox : c->st.oy) == K_VISIBLE) {
            lo = row ? c->cmin : c->sh + c->st.bw[0] + c->st.bw[2];
            if (size >= 0) lo = fminf(lo, size);
            lo = fminf(lo, it->hi);
        }
        it->lo = fmaxf(lo, row ? ui_hedge(c) : ui_vedge(c));
        if (it->hi < it->lo) it->hi = it->lo;
    }

    float total = 0;
    int lines = 0;
    float definite = row ? ch : cw;
    bool multi = row && e->st.wrap == K_WRAP;
    UiFlexLine *line = ui_new(&ui->frame_mem, (size_t)(n + 1) * sizeof *line);
    for (int i = 0; i < n || lines == 0; lines++) {
        int start = i;
        float used = 0;
        for (; i < n; i++) {
            float outer = fmaxf(items[i].lo, fminf(items[i].base, items[i].hi)) + items[i].mar;
            if (i > start && multi && used + gap + outer > space + 0.01f) break;
            used += (i > start ? gap : 0) + outer;
        }
        UiFlexItem *it = items + start;
        int m = i - start;
        float gaps = m > 1 ? gap * (float)(m - 1) : 0;
        ui_flex_resolve(it, m, space >= 0 ? space - gaps : used - gaps);

        float size = 0, line_base = 0, line_below = 0;
        used = gaps;
        int autos = 0;
        for (int k = 0; k < m; k++) {
            UiEl *c = it[k].el;
            used += it[k].main + it[k].mar;
            autos += (c->st.margin[row ? 3 : 0].unit == L_AUTO) + (c->st.margin[row ? 1 : 2].unit == L_AUTO);
            if (row) {
                ui_layout(c, cw, ch, it[k].main, ui_size(c, c->st.h, ch, true) >= 0 ? ui_clamp(c, ui_size(c, c->st.h, ch, true), ch, true) : -1);
                float outer = c->h + c->mar[0] + c->mar[2];
                if (ui_align_of(e, c) == K_BASELINE) {
                    line_base = fmaxf(line_base, ui_baseline(c) + c->mar[0]);
                    line_below = fmaxf(line_below, outer - ui_baseline(c) - c->mar[0]);
                } else size = fmaxf(size, outer);
            } else {
                if (fabsf(c->h - it[k].main) > 0.01f || c->first) ui_layout(c, cw, space, c->w, it[k].main);
                size = fmaxf(size, c->w + c->mar[1] + c->mar[3]);
            }
        }
        size = fmaxf(size, line_base + line_below);
        if (definite >= 0 && !multi) size = definite;
        total += size + (lines ? crossgap : 0);
        line[lines] = (UiFlexLine){start, m, autos, size, line_base, used};
    }

    /* align-content: what a container with flex-wrap does with room left over */
    float cross = 0, longest = 0, left = multi && definite >= 0 ? definite - total : 0, more = 0, spread = 0;
    switch (e->st.content) {
    case K_STRETCH: more = fmaxf(0, left) / (float)lines; break;
    case K_CENTER: cross = left / 2; break;
    case K_END: cross = left; break;
    case K_BETWEEN: if (lines > 1 && left > 0) spread = left / (float)(lines - 1); break;
    case K_AROUND: if (left > 0) { spread = left / (float)lines; cross = spread / 2; } break;
    case K_EVENLY: if (left > 0) cross = spread = left / (float)(lines + 1); break;
    default: break;
    }
    for (int l = 0; l < lines; l++) {
        UiFlexItem *it = items + line[l].start;
        int m = line[l].n, autos = line[l].autos;
        float size = line[l].size + more, line_base = line[l].base, used = line[l].used;
        float extra = space >= 0 ? space - used : 0, pos = 0, between = 0;
        float share = autos && extra > 0 ? extra / (float)autos : 0;
        if (!autos) switch (e->st.justify) {
            case K_CENTER: pos = extra / 2; break;
            case K_END: pos = extra; break;
            case K_BETWEEN: if (m > 1 && extra > 0) between = extra / (float)(m - 1); break;
            case K_AROUND: if (extra > 0) { between = extra / (float)m; pos = between / 2; } break;
            case K_EVENLY: if (extra > 0) pos = between = extra / (float)(m + 1); break;
            default: break;
        }
        if (l) cross += crossgap + spread;
        for (int k = 0; k < m; k++) {
            UiEl *c = it[k].el;
            int align = ui_align_of(e, c), a = row ? 0 : 3, b = row ? 2 : 1;
            bool aa = c->st.margin[a].unit == L_AUTO, ba = c->st.margin[b].unit == L_AUTO;
            if (row && align == K_STRETCH && c->st.h.unit == L_AUTO && !aa && !ba) {
                float h = ui_clamp(c, size - c->mar[0] - c->mar[2], ch, true);
                if (fabsf(h - c->h) > 0.01f) ui_layout(c, cw, ch, it[k].main, h);
            }
            float room = size - (row ? c->h : c->w) - c->mar[a] - c->mar[b], off = 0;
            if (aa || ba) off = room > 0 ? (aa && ba ? room / 2 : aa ? room : 0) : 0;
            else if (align == K_CENTER) off = room / 2;
            else if (align == K_END) off = room;
            else if (align == K_BASELINE && row) off = line_base - ui_baseline(c) - c->mar[0];
            if (c->st.margin[row ? 3 : 0].unit == L_AUTO) pos += share;
            float main = pos + c->mar[row ? 3 : 0], side = cross + off + c->mar[a];
            c->x = x0 + (row ? main : side);
            c->y = y0 + (row ? side : main);
            pos += it[k].main + it[k].mar + gap + between;
            if (c->st.margin[row ? 1 : 2].unit == L_AUTO) pos += share;
            if (e->base < 0 && c->base >= 0) e->base = c->y + c->base;
        }
        cross += size;
        longest = fmaxf(longest, used);
    }
    return row ? cross : longest;
}

/*
 * lays out e in a containing block of cbw by cbh, -1 when the height isn't
 * known. fw and fh force the border box size, -1 leaves it to the style
 */
static void ui_layout(UiEl *e, float cbw, float cbh, float fw, float fh) {
    float in[4] = {cbw, cbh, fw, fh};
    if (e->laid && !memcmp(in, e->in, sizeof in)) return;
    memcpy(e->in, in, sizeof in);
    e->laid = true;
    ui_edges(e, cbw);
    e->mt = ui_margin(e->mar[0]);
    e->mb = ui_margin(e->mar[2]);
    e->base = -1;
    e->through = false;
    if (e->img) {
        e->w = fw;
        e->h = fh;
        ui_image_size(e, cbw, cbh, &e->w, &e->h);
        e->sh = e->h - e->st.bw[0] - e->st.bw[2];
        return;
    }

    float w = fw;
    if (w < 0) {
        w = ui_size(e, e->st.w, cbw, false);
        w = ui_clamp(e, w >= 0 ? w : cbw - e->mar[1] - e->mar[3], cbw, false);
    }
    float h = fh >= 0 ? fh : ui_size(e, e->st.h, cbh, true);
    if (fh < 0 && h >= 0) h = ui_clamp(e, h, cbh, true);
    float cw = w - ui_hedge(e), ch = h >= 0 ? h - ui_vedge(e) : -1, content;
    bool block = e->parent && e->st.display != K_FLEX;
    e->w = w;
    if (ui_is(e, "input")) {
        float asc, desc, above, below;
        ui_metrics(&e->st, &asc, &desc, &above, &below);
        content = above + below;
        e->base = e->pad[0] + e->st.bw[0] + (ch >= 0 ? (ch - content) / 2 : 0) + above;
    } else if (e->st.display == K_FLEX) content = ui_flex(e, cw, ch);
    else if (e->lines) content = ui_lines(e, cw, ch);
    else {
        /* margins stay inside a box that makes its own formatting context */
        bool inside = !e->parent || fw >= 0 || e->st.oy != K_VISIBLE || e->st.display == K_INLINE_BLOCK || e->parent->st.display == K_FLEX;
        content = ui_blocks(e, cw, ch, inside, h >= 0);
    }
    e->h = h >= 0 ? h : ui_clamp(e, content + ui_vedge(e), cbh, true);
    e->sh = content + e->pad[0] + e->pad[2];
    if (h < 0 && e->h > content + ui_vedge(e) + 0.01f && e->st.display == K_FLEX) { ui_layout(e, cbw, cbh, w, e->h); return; }
    if (e->st.display == K_FLEX) for (UiEl *c = e->first; c; c = c->next) {
        /* an absolute child sits where it would as the only item */
        if (!ui_out(c)) continue;
        int j = e->st.justify, a = ui_align_of(e, c);
        float main = j == K_END ? 1 : j == K_CENTER || j == K_AROUND || j == K_EVENLY ? 0.5f : 0, cross = a == K_END ? 1 : a == K_CENTER ? 0.5f : 0;
        bool row = e->st.dir == K_ROW;
        c->flow.x = e->pad[3] + e->st.bw[3];
        c->flow.y = e->pad[0] + e->st.bw[0];
        c->flow.w = cw;
        c->flow.h = e->h - ui_vedge(e);
        c->flow.atx = row ? main : cross;
        c->flow.aty = row ? cross : main;
    }
    if (ui_is(e, "button") && e->h > content + ui_vedge(e)) {
        /* a button centers its content */
        float dy = (e->h - content - ui_vedge(e)) / 2;
        for (int i = 0; i < e->nitems; i++) { e->items[i].y += dy; if (e->items[i].kind == I_ATOM) e->items[i].el->y += dy; if (e->items[i].kind == I_OUT) e->items[i].el->flow.y += dy; }
        for (int i = 0; i < e->nfrags; i++) e->frags[i].y += dy;
        if (!e->lines) for (UiEl *c = e->first; c; c = c->next) { c->y += dy; c->flow.y += dy; }
        if (e->base >= 0) e->base += dy;
    }
    if (block && e->h == 0 && fh < 0 && e->st.oy == K_VISIBLE && e->st.display != K_INLINE_BLOCK) e->through = true;
}

/* positioning, runs over the finished layout */

/* the element an absolute box is relative to, NULL for the window */
static UiEl *ui_container(const UiEl *e) {
    if (e->st.pos == K_FIXED) return NULL;
    for (UiEl *p = e->parent; p; p = p->parent) if (p->tag && p->st.pos != K_STATIC) return p;
    return NULL;
}

/* the box e's x and y are relative to, NULL for the window */
static UiEl *ui_box(const UiEl *e) {
    if (ui_out(e)) return ui_container(e);
    UiEl *p = e->parent;
    while (p && p->st.display == K_INLINE) p = p->parent;
    return p;
}

/* where e is in the page, before scrolling */
static void ui_origin(const UiEl *e, float *x, float *y) {
    for (*x = *y = 0; e; e = ui_box(e)) { *x += e->x; *y += e->y; }
}

/* makes what scrolls around e reach down to its end */
static void ui_reach(const UiEl *e) {
    float x, y, bx, by;
    if (e->st.pos == K_FIXED) return;
    ui_origin(e, &x, &y);
    for (UiEl *b = ui_box(e); b; b = ui_box(b)) {
        if (b->st.pos == K_FIXED) return;
        if (!b->parent || b->st.oy == K_VISIBLE) continue;
        ui_origin(b, &bx, &by);
        b->sh = fmaxf(b->sh, y + e->h - by - b->st.bw[0]);
        return;
    }
    ui->root->sh = fmaxf(ui->root->sh, y + e->h);
}

/* one axis of CSS 2.1 10.3.7 and 10.6.4. from and to are the insets (NAN when
 * auto), size the border box. returns the border box's start */
static float ui_inset(float from, float to, float avail, float size, float *m0, float *m1, bool auto0, bool auto1, float flow, float room, float at) {
    if (!isnan(from) && !isnan(to)) {
        float rest = avail - from - to - size - *m0 - *m1;
        if (auto0 && auto1) { *m0 = rest > 0 ? rest / 2 : 0; *m1 = rest - *m0; }
        else if (auto0) *m0 = rest;
        else if (auto1) *m1 = rest;
    }
    if (!isnan(from)) return from + *m0;
    if (!isnan(to)) return avail - to - *m1 - size;
    return flow + (room - size - *m0 - *m1) * at + *m0;
}

static void ui_position_out(UiEl *e) {
    UiEl *cb = ui_container(e);
    float w = ui->vw, h = ui->vh, cx = 0, cy = 0, left = 0, top = 0, fx, fy;
    if (cb) {
        ui_origin(cb, &cx, &cy);
        left = cb->st.bw[3];
        top = cb->st.bw[0];
        w = cb->w - left - cb->st.bw[1];
        h = cb->h - top - cb->st.bw[2];
    }
    UiEl *flow = e->parent;
    while (flow && flow->st.display == K_INLINE) flow = flow->parent;
    ui_origin(flow, &fx, &fy);
    fx += e->flow.x - cx - left;
    fy += e->flow.y - cy - top;

    ui_edges(e, w);
    float in[4];
    for (int i = 0; i < 4; i++) in[i] = ui_px(e->st.inset[i], i % 2 ? w : h, NAN);
    const UiLen *mar = e->st.margin;
    float width = ui_size(e, e->st.w, w, false), mx = e->mar[1] + e->mar[3];
    float height = -1;
    if (e->img) ui_image_size(e, w, h, &width, &height);
    if (width < 0) {
        float start = fx + e->flow.w * e->flow.atx, avail = w - mx;
        if (!isnan(in[1]) && !isnan(in[3])) width = avail - in[1] - in[3];
        if (!isnan(in[3])) avail -= in[3];
        else if (!isnan(in[1])) avail -= in[1];
        else avail = (e->flow.atx == 0 ? w - start : e->flow.atx == 1 ? start : 2 * fminf(start, w - start)) - mx;
        if (width < 0) width = ui_fit(e, avail);
        ui_edges(e, w);
    }
    width = ui_clamp(e, width, w, false);
    if (height < 0 && ui_size(e, e->st.h, h, true) < 0 && !isnan(in[0]) && !isnan(in[2]))
        height = ui_clamp(e, h - in[0] - in[2] - e->mar[0] - e->mar[2], h, true);
    e->laid = false;
    ui_layout(e, w, h, width, height);
    e->x = left + ui_inset(in[3], in[1], w, e->w, &e->mar[3], &e->mar[1], mar[3].unit == L_AUTO, mar[1].unit == L_AUTO, fx, e->flow.w, e->flow.atx);
    e->y = top + ui_inset(in[0], in[2], h, e->h, &e->mar[0], &e->mar[2], mar[0].unit == L_AUTO, mar[2].unit == L_AUTO, fy, e->flow.h, e->flow.aty);
    ui_reach(e);
}

static void ui_shift_inline(UiEl *e, float dx, float dy) {
    if (!e->tag || e->st.display != K_INLINE) return;
    e->x += dx;
    e->y += dy;
    for (UiEl *c = e->first; c; c = c->next) ui_shift_inline(c, dx, dy);
}

static void ui_position_relative(UiEl *e) {
    UiEl *box = ui_box(e);
    if (!box) return;
    float w = box->w - ui_hedge(box), h = box->st.h.unit == L_AUTO ? -1 : box->h - ui_vedge(box), in[4];
    for (int i = 0; i < 4; i++) in[i] = ui_px(e->st.inset[i], i % 2 ? w : h, NAN);
    float dx = !isnan(in[3]) ? in[3] : !isnan(in[1]) ? -in[1] : 0, dy = !isnan(in[0]) ? in[0] : !isnan(in[2]) ? -in[2] : 0;
    if (dx == 0 && dy == 0) return;
    if (e->st.display != K_INLINE) { e->x += dx; e->y += dy; ui_reach(e); return; }
    /* an inline element is spread over the pieces of its box's lines */
    ui_shift_inline(e, dx, dy);
    bool inside = false;
    for (int i = 0; i < box->nitems; i++) {
        UiItem *it = &box->items[i];
        if (it->kind == I_OPEN && it->el == e) inside = true;
        if (!inside) continue;
        it->x += dx;
        it->y += dy;
        if (it->kind == I_ATOM) { it->el->x += dx; it->el->y += dy; }
        if (it->kind == I_OUT) { it->el->flow.x += dx; it->el->flow.y += dy; }
        if (it->kind == I_CLOSE && it->el == e) break;
    }
    for (int i = 0; i < box->nfrags; i++) {
        const UiEl *p = box->frags[i].el;
        while (p != box && p != e) p = p->parent;
        if (p == e) { box->frags[i].x += dx; box->frags[i].y += dy; }
    }
}

static void ui_position(UiEl *e) {
    if (e->st.display == K_NONE) return;
    if (ui_out(e)) ui_position_out(e);
    else if (e->st.pos == K_RELATIVE) ui_position_relative(e);
    for (UiEl *c = e->first; c; c = c->next) ui_position(c);
}

/* painting */

static UiKeep *ui_keep(uint64_t key, bool make) {
    for (UiKeep *k = ui->keep; k; k = k->next) if (k->key == key) return k;
    if (!make) return NULL;
    UiKeep *k = u_xalloc(sizeof *k);
    k->key = key;
    k->next = ui->keep;
    ui->keep = k;
    return k;
}

static bool ui_scrolls(const UiEl *e) { return e->st.oy == K_AUTO || e->st.oy == K_SCROLL || !e->parent; }
static float ui_max_scroll(const UiEl *e) {
    if (!e->parent) return fmaxf(0, fmaxf(e->h, e->sh) - ui->vh);
    return fmaxf(0, e->sh - (e->h - e->st.bw[0] - e->st.bw[2]));
}
static float ui_scroll(const UiEl *e) {
    if (!ui_scrolls(e)) return 0;
    UiKeep *k = ui_keep(e->key, false);
    return k ? fminf(k->scroll, ui_max_scroll(e)) : 0;
}

static void ui_place(UiEl *e, float ox, float oy);

static void ui_place_child(UiEl *c, float ox, float oy) {
    if (ui_out(c)) {
        const UiEl *cb = ui_container(c);
        ox = cb ? cb->ax : 0;
        oy = cb ? cb->ay - ui_scroll(cb) : c->st.pos == K_FIXED ? 0 : -ui_scroll(ui->root);
    }
    ui_place(c, ox, oy);
}

typedef struct { float top, right, view, most, thumb, thumb_at; } UiBar;

/* the scroll bar of e, false when there's nothing to scroll */
static bool ui_bar(const UiEl *e, UiBar *b) {
    b->most = ui_scrolls(e) ? ui_max_scroll(e) : 0;
    if (b->most <= 0) return false;
    b->view = e->parent ? e->h : ui->vh;
    b->top = e->parent ? e->ay : 0;
    b->right = e->parent ? e->ax + e->w : ui->vw;
    b->thumb = fmaxf(24, b->view * b->view / (b->view + b->most));
    b->thumb_at = (b->view - b->thumb) * ui_scroll(e) / b->most;
    return true;
}

/* turns relative positions into window positions */
static void ui_place(UiEl *e, float ox, float oy) {
    e->ax = ox + e->x;
    e->ay = oy + e->y;
    oy = e->ay - ui_scroll(e);
    if (e->lines) {
        for (int i = 0; i < e->nfrags; i++) { UiEl *c = e->frags[i].el; c->ax = e->ax + c->x; c->ay = oy + c->y; }
        for (int i = 0; i < e->nitems; i++) if (e->items[i].kind == I_ATOM || e->items[i].kind == I_OUT) ui_place_child(e->items[i].el, e->ax, oy);
        return;
    }
    for (UiEl *c = e->first; c; c = c->next) if (c->st.display != K_NONE) ui_place_child(c, e->ax, oy);
}

/*
 * paint order. positioned elements and flex items with a z-index are lifted
 * out of the flow and painted by z-index with the stacking context they're in.
 * shortcut: positioned inline elements stay in the flow, z-index does nothing there
 */
static bool ui_lifts(const UiEl *e) {
    return e->tag && e->st.display != K_INLINE && (e->st.pos != K_STATIC || (e->st.z_set && e->parent && e->parent->st.display == K_FLEX));
}
static bool ui_context(const UiEl *e) { return !e->parent || (ui_lifts(e) && (e->st.z_set || e->st.pos == K_FIXED)); }

typedef struct { UiEl **v; int n, cap; } UiLayers; /* sorted by z-index, then document order */

static void ui_lift(const UiEl *e, UiLayers *l) {
    for (UiEl *c = e->first; c; c = c->next) {
        if (c->st.display == K_NONE) continue;
        if (ui_lifts(c)) {
            if (l->n == l->cap) {
                l->cap = l->cap ? l->cap * 2 : 16;
                l->v = u_xrealloc(l->v, (size_t)l->cap * sizeof *l->v);
            }
            int at = l->n++;
            for (; at > 0 && l->v[at - 1]->st.z > c->st.z; at--) l->v[at] = l->v[at - 1];
            l->v[at] = c;
        }
        if (!ui_context(c)) ui_lift(c, l);
    }
}

static UiLayers ui_layers(const UiEl *e) {
    UiLayers l = {0};
    if (ui->lifted && ui_context(e)) ui_lift(e, &l);
    return l;
}

/* the inside of a box that clips, in device pixels */
static SDL_Rect ui_inside(const UiEl *e) {
    float s = ui->scale;
    return (SDL_Rect){(int)roundf((e->ax + e->st.bw[3]) * s), (int)roundf((e->ay + e->st.bw[0]) * s),
        (int)roundf((e->w - e->st.bw[1] - e->st.bw[3]) * s), (int)roundf((e->h - e->st.bw[0] - e->st.bw[2]) * s)};
}

/* what's visible of a lifted element. only boxes it's positioned in clip it,
 * so a menu can leave the list it was written in */
static SDL_Rect ui_visible(const UiEl *e) {
    SDL_Rect r = {0, 0, (int)(ui->vw * ui->scale), (int)(ui->vh * ui->scale)};
    for (const UiEl *b = ui_box(e); b; b = ui_box(b)) {
        if (!b->parent || b->st.oy == K_VISIBLE || b->st.display == K_INLINE) continue;
        SDL_Rect in = ui_inside(b), both;
        if (!SDL_GetRectIntersection(&r, &in, &both)) return (SDL_Rect){0};
        r = both;
    }
    return r;
}

static void ui_flush(void) {
    if (ui->nquads) SDL_RenderGeometry(ui->ren, ui->atlas, ui->verts, ui->nquads * 4, ui->index, ui->nquads * 6);
    ui->nquads = 0;
}

/* a quad in device pixels, u and v are atlas pixels and may run backwards */
static void ui_quad(float x, float y, float w, float h, float u0, float v0, float u1, float v1, uint32_t c) {
    if (ui->nquads == ui->capquads) {
        ui->capquads = ui->capquads ? ui->capquads * 2 : 4096;
        ui->verts = u_xrealloc(ui->verts, (size_t)ui->capquads * 4 * sizeof *ui->verts);
        ui->index = u_xrealloc(ui->index, (size_t)ui->capquads * 6 * sizeof *ui->index);
    }
    int n = ui->nquads++;
    SDL_FColor col = {(float)(c >> 24) / 255, (float)(c >> 16 & 255) / 255, (float)(c >> 8 & 255) / 255, (float)(c & 255) / 255};
    float s = 1.0f / UI_ATLAS;
    SDL_Vertex *v = ui->verts + n * 4;
    v[0] = (SDL_Vertex){{x, y}, col, {u0 * s, v0 * s}};
    v[1] = (SDL_Vertex){{x + w, y}, col, {u1 * s, v0 * s}};
    v[2] = (SDL_Vertex){{x + w, y + h}, col, {u1 * s, v1 * s}};
    v[3] = (SDL_Vertex){{x, y + h}, col, {u0 * s, v1 * s}};
    static const int order[6] = {0, 1, 2, 0, 2, 3};
    for (int i = 0; i < 6; i++) ui->index[n * 6 + i] = n * 4 + order[i];
}

static void ui_rect(float x, float y, float w, float h, uint32_t c) {
    if (w > 0 && h > 0 && (c & 255)) ui_quad(x, y, w, h, 2, 2, 2, 2, c);
}

/* a rounded box in device pixels. line 0 fills it, otherwise it's an outline */
static void ui_round(float x, float y, float w, float h, int r, int line, uint32_t c) {
    if (!(c & 255) || w <= 0 || h <= 0) return;
    if (r > w / 2) r = (int)(w / 2);
    if (r > h / 2) r = (int)(h / 2);
    if (r > 0) {
        bool fresh;
        uint64_t key = 1ull << 62 | (uint64_t)r << 20 | (uint64_t)line;
        UiSprite *s = ui_sprite(key, 0, 0, &fresh);
        if (fresh) {
            s->key = 0;
            ui_nsprites--;
            s = ui_sprite(key, r, r, &fresh);
            if (!s) { ui_flush(); ui_atlas_reset(); s = ui_sprite(key, r, r, &fresh); }
            if (!s) return;
            unsigned char *a = u_xalloc((size_t)r * (size_t)r);
            for (int j = 0; j < r; j++)
                for (int i = 0; i < r; i++) {
                    float d = hypotf((float)r - (float)i - 0.5f, (float)r - (float)j - 0.5f);
                    float cover = fmaxf(0, fminf(1, (float)r - d + 0.5f));
                    if (line) cover -= fmaxf(0, fminf(1, (float)(r - line) - d + 0.5f));
                    a[j * r + i] = (unsigned char)lroundf(fmaxf(0, cover) * 255);
                }
            ui_upload(s, a, r);
            free(a);
        }
        float u = (float)s->x, v = (float)s->y, R = (float)r;
        ui_quad(x, y, R, R, u, v, u + R, v + R, c);
        ui_quad(x + w - R, y, R, R, u + R, v, u, v + R, c);
        ui_quad(x, y + h - R, R, R, u, v + R, u + R, v, c);
        ui_quad(x + w - R, y + h - R, R, R, u + R, v + R, u, v, c);
    }
    float R = (float)r, L = (float)line;
    if (line) {
        ui_rect(x + R, y, w - 2 * R, L, c);
        ui_rect(x + R, y + h - L, w - 2 * R, L, c);
        float top = r ? R : L;
        ui_rect(x, y + top, L, h - 2 * top, c);
        ui_rect(x + w - L, y + top, L, h - 2 * top, c);
    } else {
        ui_rect(x + R, y, w - 2 * R, h, c);
        ui_rect(x, y + R, R, h - 2 * R, c);
        ui_rect(x + w - R, y + R, R, h - 2 * R, c);
    }
}

static void ui_draw_box(const UiStyle *st, float x, float y, float w, float h) {
    float s = ui->scale, x0 = roundf(x * s), y0 = roundf(y * s), x1 = roundf((x + w) * s), y1 = roundf((y + h) * s);
    int r = (int)roundf(ui_px(st->radius, fminf(w, h), 0) * s);
    ui_round(x0, y0, x1 - x0, y1 - y0, r, 0, st->bg);
    float b[4];
    bool same = true;
    for (int i = 0; i < 4; i++) {
        b[i] = st->bw[i] > 0 ? fmaxf(1, floorf(st->bw[i] * s)) : 0;
        same &= b[i] == b[0] && st->bcolor[i] == st->bcolor[0];
    }
    if (same) { if (b[0] > 0) ui_round(x0, y0, x1 - x0, y1 - y0, r, (int)b[0], st->bcolor[0]); return; }
    ui_rect(x0, y0, x1 - x0, b[0], st->bcolor[0]);
    ui_rect(x0, y1 - b[2], x1 - x0, b[2], st->bcolor[2]);
    ui_rect(x0, y0 + b[0], b[3], y1 - y0 - b[0] - b[2], st->bcolor[3]);
    ui_rect(x1 - b[1], y0 + b[0], b[1], y1 - y0 - b[0] - b[2], st->bcolor[1]);
}

/* the characters from a to b are selected, that's only their color here */
static void ui_draw_text(const UiStyle *st, const char *t, int n, float x, float base, float w, int a, int b) {
    float s = ui->scale, pen = x * s, y = roundf(base * s);
    UiFace *f = ui_font(st);
    for (int i = 0, size; i < n; i += size) {
        float at = floorf(pen * 4 + 0.5f) / 4, px = floorf(at);
        const UiSprite *g = ui_glyph(f, st->size, u_utf8_decode((const unsigned char *)t + i, (size_t)(n - i), &size), (int)((at - px) * 4));
        if (g->w) ui_quad(px + (float)g->left, y - (float)g->top, (float)g->w, (float)g->h, (float)g->x, (float)g->y, (float)(g->x + g->w), (float)(g->y + g->h), i >= a && i < b ? 0xffffffff : st->color);
        pen += g->adv * s;
    }
    if (st->decor != K_NONE) {
        float thick = fmaxf(1, roundf(st->size * s / 16));
        ui_rect(roundf(x * s), y + (st->decor == K_UNDERLINE ? roundf(st->size * s / 9) : -roundf(st->size * s * 0.3f)), roundf(w * s), thick, st->color);
    }
}

static void ui_clip(const SDL_Rect *r) {
    ui_flush();
    SDL_SetRenderClipRect(ui->ren, r);
}

static void ui_draw_image(UiEl *e, const SDL_Rect *clip) {
    float s = ui->scale;
    int x0 = (int)roundf((e->ax + e->st.bw[3] + e->pad[3]) * s), y0 = (int)roundf((e->ay + e->st.bw[0] + e->pad[0]) * s);
    int w = (int)roundf((e->ax + e->w - e->st.bw[1] - e->pad[1]) * s) - x0, h = (int)roundf((e->ay + e->h - e->st.bw[2] - e->pad[2]) * s) - y0;
    SDL_Rect box = {x0, y0, w, h};
    if (w <= 0 || h <= 0 || (int64_t)w * h > UI_MAX_PIXELS || !SDL_HasRectIntersection(&box, clip)) return;
    /* shortcut: one radius for all corners, right as long as border and padding are even */
    int radius = (int)fmaxf(0, roundf((ui_px(e->st.radius, fminf(e->w, e->h), 0) - e->st.bw[0] - e->pad[0]) * s));
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;
    UiPic *p = e->img->pics, *old = NULL;
    for (; p && !(p->w == w && p->h == h && p->fit == e->st.fit && p->radius == radius && p->scale == s); p = p->sibling)
        if (p->tex && (!old || p->seen > old->seen)) old = p;
    if (!p) {
        p = u_xalloc(sizeof *p);
        *p = (UiPic){.next = ui_pics, .sibling = e->img->pics, .path = e->img->path, .w = w, .h = h, .fit = e->st.fit, .radius = radius, .scale = s, .img = e->img};
        ui_pics = e->img->pics = p;
        for (UiPic *q = p->sibling; q; q = q->sibling) if (q->tex && (!old || q->seen > old->seen)) old = q;
    }
    p->seen = ui_drawn;
    /* while a new size is on its way the last one stands in */
    SDL_Texture *tex = p->tex ? p->tex : old ? old->tex : NULL;
    if (!tex) return;
    ui_flush();
    SDL_RenderTexture(ui->ren, tex, NULL, &(SDL_FRect){(float)x0, (float)y0, (float)w, (float)h});
}

static UiEl *ui_hit(UiEl *e, float x, float y);
static UiEl *ui_find(UiEl *e, uint64_t key);
static UiEl *ui_scroller(const UiEl *e);
static float ui_max_scroll(const UiEl *e);
static void ui_rebuild(void);
static double ui_now(void);

/*
 * selecting text. in an input it's between the caret and the anchor of its
 * UiKeep. outside of inputs both ends are a text node and an offset in it, so
 * they survive new layouts, and every frame marks the words between them
 */

static bool ui_word_char(uint32_t c) {
    return c == '_' || (c < 128 ? isalnum((int)c) : !((c >= 0xA0 && c < 0xC0) || (c >= 0x2000 && c < 0x2070) || (c >= 0x3000 && c < 0x3040)));
}

/* the end of the word, the sign or the spaces that start at i, split like
 * Chromium does: don't and 3.14 are one word, a-b is three */
static int ui_segment(const char *s, int len, int i) {
    int size;
    if (ui_space(s[i])) { while (i < len && ui_space(s[i])) i++; return i; }
    if (!ui_word_char(u_utf8_decode((const unsigned char *)s + i, (size_t)(len - i), &size))) return i + size;
    for (i += size; i < len; i += size) {
        if (ui_word_char(u_utf8_decode((const unsigned char *)s + i, (size_t)(len - i), &size))) continue;
        unsigned char before = (unsigned char)s[i - 1], after = i + 1 < len ? (unsigned char)s[i + 1] : ' ';
        bool digits = isdigit(before) && isdigit(after), letters = (isalpha(before) || before > 127) && (isalpha(after) || after > 127);
        if (!((s[i] == '.' || s[i] == '\'') && (digits || letters)) && !(s[i] == ',' && digits)) break;
    }
    return i;
}

static int ui_word_left(const char *s, int at) {
    int last = 0;
    for (int i = 0; i < at; i = ui_segment(s, at, i)) if (!ui_space(s[i])) last = i;
    return last;
}

static int ui_word_right(const char *s, int len, int at) {
    while (at < len && ui_space(s[at])) at++;
    return at < len ? ui_segment(s, len, at) : len;
}

/* the word at an offset. a double click right behind a word means that word,
 * Chromium takes the space there */
static void ui_word_at(const char *s, int at, bool press, int *from, int *to) {
    int len = (int)strlen(s);
    if (at > 0 && (at >= len || (press && ui_space(s[at])))) at--;
    for (*from = *to = 0; *to < len && *to <= at;) { *from = *to; *to = ui_segment(s, len, *from); }
}

/* the offset closest to x, which counts from the start of the text */
static int ui_offset(const UiStyle *st, const char *s, int n, float x) {
    UiFace *f = ui_font(st);
    float pen = 0;
    for (int i = 0, size; i < n; i += size) {
        float adv = ui_glyph(f, st->size, u_utf8_decode((const unsigned char *)s + i, (size_t)(n - i), &size), 0)->adv;
        if (x < pen + adv / 2) return i;
        pen += adv;
    }
    return n;
}

static void ui_caret(uint64_t key, int at) {
    UiKeep *k = ui_keep(key, true);
    k->caret = k->anchor = at;
    k->last = E_OTHER;
}

/* the selection of an input. its text may have changed since */
static UiKeep *ui_selected(const UiEl *e, int *from, int *to) {
    UiKeep *k = ui_keep(e->key, true);
    int len = (int)strlen(e->value), *ends[2] = {&k->caret, &k->anchor};
    for (int i = 0; i < 2; i++) {
        if (*ends[i] > len) *ends[i] = len;
        while (*ends[i] > 0 && ((unsigned char)e->value[*ends[i]] & 0xC0) == 0x80) --*ends[i];
    }
    *from = k->caret < k->anchor ? k->caret : k->anchor;
    *to = k->caret < k->anchor ? k->anchor : k->caret;
    return k;
}

/* the alt text of an image has no key, it stands in for a picture */
static bool ui_selectable(const UiItem *it) { return it->kind == I_WORD && it->el->key && it->el->st.select != K_NONE; }

/* a place for the caret: an offset in a text node, or some element without text.
 * wrapped: after the last word of a line that goes on in the next one.
 * instead: the mouse is on something that can't be selected.
 * input: it's right above an input, a selection that starts there would stay in it */
typedef struct { const UiEl *el; int at; bool wrapped, instead, input; } UiSpot;

static UiSpot ui_spot(const UiEl *e, float x, float y);

static UiSpot ui_item_spot(const UiItem *it, float x, float y, float left) {
    if (it->kind != I_WORD) return ui_spot(it->el, x, y);
    return (UiSpot){it->el, (int)(it->s - it->el->text) + ui_offset(&it->el->st, it->s, it->n, x - left), false};
}

/* the place in one line of e, the items from i to end. side: -1 its start, 1 its end, 0 by x */
static UiSpot ui_line_spot(const UiEl *e, int i, int end, float x, float y, int side) {
    const UiItem *before = NULL;
    float gap = 0;
    for (int k = i; k < end; k++) {
        const UiItem *it = &e->items[k];
        gap += it->space;
        if (it->kind != I_WORD && it->kind != I_ATOM) continue;
        float left = e->ax + it->x;
        if (side < 0) return ui_item_spot(it, left, y, left);
        if (side == 0 && x < left) {
            /* the first half of a space belongs to the word before it */
            bool half = before && before->kind == I_WORD && gap > 0 && x - (e->ax + before->x + before->w) < gap / 2;
            return half ? ui_item_spot(before, left, y, left - before->w - gap) : ui_item_spot(it, left, y, left);
        }
        if (side == 0 && x < left + it->w) return ui_item_spot(it, x, y, left);
        before = it;
        gap = 0;
    }
    float left = e->ax + before->x;
    UiSpot spot = ui_item_spot(before, left + before->w, y, left);
    if (before->kind == I_WORD) spot.at = (int)(before->s - before->el->text) + before->n;
    spot.wrapped = end < e->nitems && e->items[end - 1].kind != I_BREAK;
    return spot;
}

/* where a click at a window position in the block e puts the caret. this goes
 * the way Chromium goes (PhysicalBoxFragment::PositionForPoint): the space
 * above a block belongs to that block, and next to flex items the closest one
 * counts */
static UiSpot ui_spot(const UiEl *e, float x, float y) {
    if (!e->lines) {
        const UiEl *best = NULL;
        float least = INFINITY;
        for (const UiEl *c = e->first; c; c = c->next) {
            if (c->st.display == K_NONE || c->rows || ui_out(c) || c->h <= 0) continue;
            if (e->st.display != K_FLEX) { best = c; if (y < roundf(c->ay + c->h)) break; continue; }
            float dx = c->ax > x ? c->ax - x : fmaxf(0, x + 1 - c->ax - c->w), dy = c->ay > y ? c->ay - y : fmaxf(0, y + 1 - c->ay - c->h);
            if (dx * dx + dy * dy < least) { least = dx * dx + dy * dy; best = c; }
        }
        return best ? ui_spot(best, x, y) : (UiSpot){e, 0, false};
    }
    float oy = e->ay - ui_scroll(e);
    int from = -1, to = 0;
    for (int i = 0, end; i < e->nitems; i = end) {
        /* one line: up to a break or an item with another baseline */
        bool any = false;
        const UiItem *first = NULL;
        for (end = i; end < e->nitems; end++) {
            const UiItem *it = &e->items[end];
            if (it->kind == I_BREAK) { end++; break; }
            if (it->kind == I_OUT) continue;
            if (first && it->y != first->y) break;
            if (!first) first = it;
            any |= it->kind == I_WORD || it->kind == I_ATOM;
        }
        if (!any) continue;
        if (y < oy + first->y - first->above && from < 0) return ui_line_spot(e, i, end, x, y, -1);
        from = i;
        to = end;
        if (y < oy + first->y + first->below) return ui_line_spot(e, i, end, x, y, 0);
    }
    return from < 0 ? (UiSpot){e, 0, false} : ui_line_spot(e, from, to, x, y, 1);
}

/* the last word before an element and the first one after it */
typedef struct { bool seen; const UiItem *before, *after; } UiAround;

static void ui_around(const UiEl *e, const UiEl *target, UiAround *a) {
    if (e->st.display == K_NONE) return;
    if (e == target) a->seen = true;
    if (!e->lines) { for (const UiEl *c = e->first; c; c = c->next) ui_around(c, target, a); return; }
    for (int i = 0; i < e->nitems; i++) {
        const UiItem *it = &e->items[i];
        if (it->kind == I_ATOM || it->kind == I_OUT) ui_around(it->el, target, a);
        if (it->kind == I_WORD && it->el == target) { a->seen = true; continue; }
        if (!ui_selectable(it)) continue;
        if (!a->seen) a->before = it;
        else if (!a->after) a->after = it;
    }
}

static const UiEl *ui_block(const UiEl *e) {
    while (e->parent && (!e->tag || e->st.display == K_INLINE) && !e->nitems) e = e->parent;
    return e;
}

static bool ui_inside_of(const UiItem *it, const UiEl *block) {
    const UiEl *e = it ? it->el : NULL;
    while (e && e != block) e = e->parent;
    return e;
}

/* the place the mouse means. what can't be selected stands for the text after it */
static bool ui_mouse_spot(UiSpot *spot) {
    float x = fmaxf(0, fminf(ui->vw - 1, ui->mx)), y = fmaxf(0, fminf(ui->vh - 1, ui->my));
    const UiEl *e = ui_hit(ui->root, x, y);
    *spot = ui_spot(ui_block(e ? e : ui->root), x, y);
    if (!spot->el->tag && spot->el->text && spot->el->key && spot->el->st.select != K_NONE) return true;
    bool input = ui_is(spot->el, "input") && y < spot->el->ay;
    UiAround a = {0};
    ui_around(ui->root, spot->el, &a);
    const UiEl *block = ui_block(spot->el);
    bool back = a.before && (!a.after || (!ui_inside_of(a.after, block) && ui_inside_of(a.before, block)));
    const UiItem *it = back ? a.before : a.after;
    if (it) *spot = (UiSpot){it->el, (int)(it->s - it->el->text) + (back ? it->n : 0), false, e && (e->st.select == K_NONE || ui_is(e, "input") || ui_is(e, "button")), input};
    return it;
}

/* whether there's text to select right under the mouse */
static bool ui_over_text(const UiEl *e) {
    e = ui_block(e);
    for (int i = 0; i < e->nitems; i++) {
        const UiItem *it = &e->items[i];
        float left = e->ax + it->x, base = e->ay - ui_scroll(e) + it->y;
        if (ui_selectable(it) && ui->mx >= left - it->space && ui->mx < left + it->w && ui->my >= base - it->above && ui->my < base + it->below) return true;
    }
    return false;
}

/* the first and the last word in e */
static void ui_ends(const UiEl *e, const UiItem *ends[2]) {
    if (e->st.display == K_NONE) return;
    if (!e->lines) for (const UiEl *c = e->first; c; c = c->next) ui_ends(c, ends);
    else for (int i = 0; i < e->nitems; i++) {
        const UiItem *it = &e->items[i];
        if (it->kind == I_ATOM || it->kind == I_OUT) ui_ends(it->el, ends);
        if (!ui_selectable(it)) continue;
        if (!ends[0]) ends[0] = it;
        ends[1] = it;
    }
}

#define UI_START 1 /* before all text and after it, for Ctrl+A. no text node has these keys */
#define UI_END 2

/* missing: some of the selected rows aren't built */
typedef struct { int ends, lines; bool passed[2], space, missing, begun; USb *out; } UiMark;

/* marks the selected words in document order. with out it collects them too,
 * elements that aren't inline start and end a line there */
static void ui_mark(UiEl *e, UiMark *m, bool inside_line) {
    if (e->rows) {
        m->missing |= m->ends == 1;
        for (int k = 0; k < 2; k++) {
            if (m->passed[k] || ui->sel[k].list != e->rows->key || ui->sel[k].row < e->row || ui->sel[k].row >= e->row + e->nrows) continue;
            m->passed[k] = m->missing = true;
            m->ends++;
        }
        return;
    }
    if (e->st.display == K_NONE) return;
    if (!inside_line && !m->lines) m->lines = 1;
    if (!e->lines) for (UiEl *c = e->first; c; c = c->next) ui_mark(c, m, false);
    else for (int i = 0; i < e->nitems; i++) {
        UiItem *it = &e->items[i];
        if (it->space > 0) m->space = true;
        if (it->kind == I_BREAK) m->lines++;
        if (it->kind == I_ATOM || it->kind == I_OUT) ui_mark(it->el, m, it->kind == I_ATOM);
        if (it->kind != I_WORD) continue;
        int from = m->ends == 1 ? 0 : -1, to = it->n, off = (int)(it->s - it->el->text);
        for (int k = 0; k < 2; k++) {
            if (m->passed[k] || ui->sel[k].key != it->el->key || ui->sel[k].at > off + it->n) continue;
            int at = ui->sel[k].at > off ? ui->sel[k].at - off : 0;
            m->passed[k] = true;
            if (m->ends++ == 0) from = at;
            else { to = at > from ? at : from; from = at < from ? at : from; }
        }
        bool on = from >= 0 && ui_selectable(it);
        it->a = on ? from : 0;
        it->b = on ? to : 0;
        it->more = m->ends == 1;
        if (!on) continue;
        if (m->out) {
            if (m->begun) while (m->lines > 0) { sb_putc(m->out, '\n'); m->lines--; m->space = false; }
            if (m->begun && m->space) sb_putc(m->out, ' ');
            sb_putn(m->out, it->s + it->a, (size_t)(it->b - it->a));
        }
        m->begun = true;
        m->lines = 0;
        m->space = false;
    }
    /* Chromium leaves an empty line below paragraphs with a margin */
    int lines = ui_is(e, "p") && e->mar[2] * 2 >= e->st.size ? 2 : 1;
    if (!inside_line && m->lines < lines) m->lines = lines;
}

static const UiEl *ui_text_node(const UiEl *e, uint64_t key) {
    if (!e->tag && e->text && e->key == key) return e;
    for (const UiEl *c = e->first; c; c = c->next) { const UiEl *t = ui_text_node(c, key); if (t) return t; }
    return NULL;
}

/* remembers which row of a u-virtual list an end is in
 * shortcut: only the closest list, one inside another loses the end when both scroll away */
static void ui_find_row(UiEnd *end, const UiEl *text) {
    end->list = 0;
    for (const UiEl *e = text; e; e = e->parent)
        for (const UiList *l = ui->lists; l; l = l->next) {
            if (!l->keep || l->parent != e->parent) continue;
            int i = l->from;
            for (const UiEl *row = l->first; row && i < l->to; row = row->next, i++) {
                if (row != e) continue;
                end->list = l->keep->key;
                end->row = i;
                return;
            }
        }
}

static bool ui_end_in(const UiEl *e, const UiEnd *end) {
    if (e->rows) return end->list == e->rows->key && end->row >= e->row && end->row < e->row + e->nrows;
    return !e->tag && e->text && e->key == end->key;
}

/* which of two ends comes first in the document, 0 when neither is there */
static int ui_first_end(const UiEl *e, const UiEnd *a, const UiEnd *b) {
    bool in_a = ui_end_in(e, a), in_b = ui_end_in(e, b);
    if (in_a && in_b) return (e->rows && a->row != b->row ? a->row < b->row : a->at <= b->at) ? 1 : 2;
    if (in_a || in_b) return in_a ? 1 : 2;
    for (const UiEl *c = e->first; c; c = c->next) { int first = ui_first_end(c, a, b); if (first) return first; }
    return 0;
}

static bool ui_mark_selection(USb *out) {
    UiMark m = {.out = out};
    for (int k = 0; k < 2; k++) {
        if (ui->sel[k].key == UI_START) { m.passed[k] = true; m.ends++; }
        const UiEl *e = ui_text_node(ui->root, ui->sel[k].key);
        if (!e) continue;
        ui_find_row(&ui->sel[k], e);
        int len = (int)strlen(e->text);
        while (len > 0 && ui_space(e->text[len - 1])) len--;
        if (ui->sel[k].at > len) ui->sel[k].at = len;
    }
    ui_mark(ui->root, &m, false);
    for (int k = 0; k < 2; k++) if (ui->sel[k].key == UI_END) m.ends++;
    if (m.ends == 2) return !m.missing;
    /* the text one of the ends was in is gone */
    ui->sel[0].key = ui->sel[1].key = 0;
    ui_mark(ui->root, &(UiMark){0}, false);
    return true;
}

/* the selected text, or NULL. the caller frees it. elements found before this
 * may be gone after it */
static char *ui_selection(void) {
    USb sb = {0};
    UiEl *e = ui_find(ui->root, ui->focus);
    if (e && ui_is(e, "input")) {
        int from, to;
        ui_selected(e, &from, &to);
        if (from < to) sb_putn(&sb, e->value + from, (size_t)(to - from));
    } else if (ui->sel[0].key && !ui_mark_selection(&sb)) {
        sb.len = 0;
        ui->copying = true;
        ui_rebuild();
        if (ui->sel[0].key) ui_mark_selection(&sb);
        ui->copying = false;
        ui_rebuild();
        ui->dirty = true;
    }
    if (sb.len) return sb.buf;
    free(sb.buf);
    return NULL;
}

/* Linux pastes the last selection with the middle button */
static void ui_copy_primary(void) {
    char *text = ui_selection();
    if (text) SDL_SetPrimarySelectionText(text);
    free(text);
}

/* the character, word or paragraph the mouse is at. false when there's no text */
static bool ui_at_mouse(int grain, bool press, UiEnd ends[2]) {
    UiSpot spot;
    if (!ui_mouse_spot(&spot)) return false;
    if (spot.instead && !press) grain = 1;
    if (spot.input && press && grain == 1) return false;
    const UiEl *from = spot.el, *to = spot.el;
    int a = spot.at, b = spot.at, len = (int)strlen(from->text);
    while (len > 0 && ui_space(from->text[len - 1])) len--;
    if (grain == 2) {
        UiAround around = {0};
        ui_around(ui->root, from, &around);
        bool goes_on = ui_inside_of(around.after, ui_block(from));
        /* after the last word of a paragraph comes the line break, but at the very end it's that word */
        if (spot.at < len || !around.after || spot.wrapped) ui_word_at(from->text, spot.at - (spot.wrapped && spot.at > 0), press, &a, &b);
        if ((b > len && goes_on) || (!press && spot.at >= len && around.after && !spot.wrapped)) { to = around.after->el; b = (int)(around.after->s - to->text); }
    } else if (grain == 3) {
        const UiItem *words[2] = {0};
        ui_ends(ui_block(from), words);
        from = words[0]->el;
        to = words[1]->el;
        a = (int)(words[0]->s - from->text);
        b = (int)(words[1]->s - to->text) + words[1]->n;
    }
    ends[0] = (UiEnd){.key = from->key, .at = a};
    ends[1] = (UiEnd){.key = to->key, .at = b};
    ui_find_row(&ends[0], from);
    ui_find_row(&ends[1], to);
    return true;
}

/* where the mouse is in an input's text. above the line is its start, below it its end */
static int ui_input_offset(const UiEl *e, const UiKeep *k) {
    int len = (int)strlen(e->value);
    if (ui->my < e->ay + e->st.bw[0] + e->pad[0]) return 0;
    if (ui->my >= e->ay + e->h - e->st.bw[2] - e->pad[2]) return len;
    return ui_offset(&e->st, e->value, len, ui->mx - e->ax - e->pad[3] - e->st.bw[3] + k->shift);
}

/* follows the mouse with the end of the selection, by the grain it started with */
static void ui_select_to_mouse(void) {
    if (ui->selecting == 2) {
        UiEl *e = ui_find(ui->root, ui->focus);
        if (!e || !ui_is(e, "input")) return;
        UiKeep *k = ui_keep(e->key, true);
        int len = (int)strlen(e->value), at = ui_input_offset(e, k), from = at, to = at;
        if (ui->grain == 2) ui_word_at(e->value, at, false, &from, &to);
        if (ui->grain == 3) { from = 0; to = len; }
        bool back = ui->grain > 1 && from < ui->pressed[0].at;
        if (ui->grain > 1) k->anchor = ui->pressed[back].at;
        k->caret = back ? from : ui->grain > 1 && to < ui->pressed[1].at ? ui->pressed[1].at : to;
        ui->dirty = true;
        return;
    }
    UiEnd at[2];
    if (!ui_at_mouse(ui->grain, false, at)) return;
    if (ui->grain > 1) {
        bool back = ui_first_end(ui->root, &at[0], &ui->pressed[0]) == 1;
        ui->sel[0] = ui->pressed[back];
        ui->sel[1] = back ? at[0] : ui_first_end(ui->root, &at[1], &ui->pressed[1]) == 1 ? ui->pressed[1] : at[1];
    } else ui->sel[1] = at[1];
    ui->dirty = true;
}

/* scrolls while the mouse is held close to an edge or outside. a frame moves by
 * how far it is past the last 20 pixels, like in Chromium, but not by more than 40 */
static void ui_select_scroll(void) {
    double now = ui_now();
    if (now - ui->select_tick < 16) return;
    ui->select_tick = now;
    UiEl *e = ui_find(ui->root, ui->selecting == 2 ? ui->focus : ui->select_box);
    if (ui->selecting == 2) { if (e && (ui->mx < e->ax || ui->mx > e->ax + e->w)) ui_select_to_mouse(); return; }
    for (; e; e = ui_scroller(e)) {
        float top = e->parent ? e->ay : 0, bottom = e->parent ? e->ay + e->h : ui->vh, at = ui_scroll(e);
        top = fmaxf(top, 0) + 20;
        bottom = fminf(bottom, ui->vh) - 20;
        float by = ui->my < top ? fmaxf(-40, ui->my - top) : ui->my > bottom ? fminf(40, ui->my - bottom) : 0;
        float next = fmaxf(0, fminf(ui_max_scroll(e), at + by));
        if (next == at) continue;
        ui_keep(e->key, true)->scroll = next;
        ui->dirty = ui->moved = true;
        return;
    }
}

/* the mouse went down on e, which has the focus if it's an input */
static void ui_select_start(UiEl *e, int clicks, bool extend) {
    ui->selecting = 0;
    ui->grain = extend || clicks < 2 ? 1 : clicks == 2 ? 2 : 3;
    if (e && ui_is(e, "input") && ui->focus == e->key) {
        UiKeep *k = ui_keep(e->key, true);
        int len = (int)strlen(e->value), at = ui_input_offset(e, k);
        k->last = E_OTHER;
        k->caret = at;
        if (!extend) k->anchor = at;
        if (ui->grain == 2) ui_word_at(e->value, at, true, &k->anchor, &k->caret);
        if (ui->grain == 3) { k->anchor = 0; k->caret = len; }
        ui->pressed[0].at = k->anchor;
        ui->pressed[1].at = k->caret;
        ui->sel[0].key = ui->sel[1].key = 0;
        ui->selecting = 2;
    } else {
        for (UiEl *p = e; p; p = p->parent) if (ui_is(p, "input") || ui_is(p, "button")) return;
        if (e && e->st.select == K_NONE) return;
        if (!ui_at_mouse(ui->grain, true, ui->pressed)) return;
        if (!extend || !ui->sel[0].key) ui->sel[0] = ui->pressed[0];
        ui->sel[1] = ui->pressed[1];
        ui->selecting = 1;
        UiEl *box = e ? ui_scrolls(e) ? e : ui_scroller(e) : NULL;
        ui->select_box = box ? box->key : ui->root->key;
    }
    ui->dirty = true;
}

/* what Chromium puts behind selected text */
#define UI_SELECTED 0x0041c5cc

static void ui_paint(UiEl *e, SDL_Rect clip);

static void ui_paint_layers(const UiLayers *l, bool below, SDL_Rect clip) {
    for (int i = 0; i < l->n; i++) {
        if ((l->v[i]->st.z < 0) != below) continue;
        SDL_Rect r = ui_visible(l->v[i]);
        if (r.w <= 0 || r.h <= 0) continue;
        ui_clip(&r);
        ui_paint(l->v[i], r);
        ui_clip(&clip);
    }
}

/* the baseline of the first line in e, -1 without one. e->base is the last line's */
static float ui_first_line(const UiEl *e) {
    if (e->lines) {
        for (int i = 0; i < e->nitems; i++) if (e->items[i].kind != I_OUT && e->items[i].kind != I_BREAK) return e->items[i].y;
        return -1;
    }
    for (const UiEl *c = e->first; c; c = c->next) {
        float base = ui_flows(c) ? ui_first_line(c) : -1;
        if (base >= 0) return c->y + base;
    }
    return -1;
}

/* e and what's in its flow, on top of the layers with a negative z-index */
static void ui_paint_flow(UiEl *e, SDL_Rect clip, const UiLayers *layers) {
    float s = ui->scale;
    if (e->parent && e->st.oy != K_VISIBLE && (e->ay * s > (float)(clip.y + clip.h) || (e->ay + e->h) * s < (float)clip.y)) return;
    if (e->parent) ui_draw_box(&e->st, e->ax, e->ay, e->w, e->h);
    bool clipped = e->parent && e->st.oy != K_VISIBLE;
    SDL_Rect outer = clip;
    if (clipped) {
        SDL_Rect r = ui_inside(e);
        if (!SDL_GetRectIntersection(&r, &outer, &clip)) return;
        ui_clip(&clip);
    }
    ui_paint_layers(layers, true, clip);
    float oy = e->ay - ui_scroll(e), lo = (float)clip.y / s, hi = (float)(clip.y + clip.h) / s;
    if (e->st.display == K_LIST_ITEM && e->st.list == K_DISC) {
        float d = roundf(e->st.size * 0.35f), line = ui_first_line(e), base = line >= 0 ? line : e->st.size;
        ui_round(roundf((e->ax - e->st.size) * s), roundf((e->ay + base - e->st.size * 0.3f - d / 2) * s), d * s, d * s, (int)(d * s / 2), 0, e->st.color);
    }
    if (e->img) ui_draw_image(e, &clip);
    else if (ui_is(e, "input")) {
        bool focus = ui->focus == e->key, empty = !*e->value;
        UiStyle st = e->st;
        const char *t = empty && e->text ? e->text : e->value;
        if (empty) st.color = 0x757575ff;
        float x = e->ax + e->pad[3] + e->st.bw[3], room = e->w - ui_hedge(e), asc, desc, above, below;
        UiKeep *k = focus ? ui_keep(e->key, true) : NULL;
        int from = 0, to = 0;
        float caret = 0, shift = 0;
        if (k) {
            ui_selected(e, &from, &to);
            caret = ui_width(&st, e->value, k->caret);
            /* scrolls no further than it takes to see the caret */
            k->shift = fminf(k->shift, fmaxf(0, ui_width(&st, e->value, (int)strlen(e->value)) - room + 2));
            shift = k->shift = fmaxf(fminf(k->shift, caret), caret - room + 2);
        }
        SDL_Rect r = {(int)(x * s), (int)(e->ay * s), (int)ceilf(room * s), (int)(e->h * s)}, inner;
        if (SDL_GetRectIntersection(&r, &clip, &inner)) {
            ui_clip(&inner);
            ui_metrics(&st, &asc, &desc, &above, &below);
            if (from < to) {
                float left = roundf((x - shift + ui_width(&st, t, from)) * s), right = roundf((x - shift + ui_width(&st, t, to)) * s);
                float top = roundf((e->ay + e->base - above) * s);
                ui_rect(left, top, right - left, roundf((e->ay + e->base + below) * s) - top, UI_SELECTED);
            }
            ui_draw_text(&st, t, (int)strlen(t), x - shift, e->ay + e->base, 0, from, to);
            if (k && from == to) {
                ui_rect(roundf((x + caret - shift) * s), roundf((e->ay + e->base - asc) * s), fmaxf(1, roundf(s)), roundf((asc + desc) * s), e->st.color);
            }
            if (k) {
                SDL_SetTextInputArea(ui->win, &(SDL_Rect){(int)(x + caret - shift), (int)e->ay, 1, (int)e->h}, 0);
            }
            ui_clip(&clip);
        }
    } else if (e->lines) {
        for (int i = 0; i < e->nfrags; i++) {
            UiFrag *f = &e->frags[i];
            if (oy + f->y + f->h >= lo && oy + f->y <= hi) ui_draw_box(&f->el->st, e->ax + f->x, oy + f->y, f->w, f->h);
        }
        for (int i = 0; i < e->nitems; i++) {
            UiItem *it = &e->items[i];
            if (it->kind == I_ATOM) { if (!ui_lifts(it->el)) ui_paint(it->el, clip); }
            else if (it->kind == I_WORD && oy + it->y + it->el->st.size >= lo && oy + it->y - it->el->st.size * 2 <= hi) {
                /* a decoration runs through the space to the next word */
                bool on = i + 1 < e->nitems && e->items[i + 1].el == it->el && e->items[i + 1].y == it->y;
                if (it->a < it->b || (it->more && ui_selectable(it))) {
                    const UiStyle *st = &it->el->st;
                    int j = i + 1;
                    while (it->more && j < e->nitems && e->items[j].kind != I_WORD && e->items[j].kind != I_ATOM && e->items[j].kind != I_BREAK) j++;
                    float end = it->more && j < e->nitems && e->items[j].kind != I_BREAK && e->items[j].y == it->y ? e->items[j].x : it->x + ui_width(st, it->s, it->b);
                    float left = roundf((e->ax + it->x + ui_width(st, it->s, it->a)) * s), top = roundf((oy + it->y - it->above) * s);
                    ui_rect(left, top, roundf((e->ax + end) * s) - left, roundf((oy + it->y + it->below) * s) - top, UI_SELECTED);
                }
                ui_draw_text(&it->el->st, it->s, it->n, e->ax + it->x, oy + it->y, on ? e->items[i + 1].x - it->x : it->w, it->a, it->b);
            }
        }
    } else for (UiEl *c = e->first; c; c = c->next) if (c->st.display != K_NONE && !ui_lifts(c)) ui_paint(c, clip);
    UiBar bar;
    if (ui_bar(e, &bar)) ui_round(roundf((bar.right - 9) * s), roundf((bar.top + bar.thumb_at) * s), 7 * s, bar.thumb * s, (int)(3 * s), 0, 0x00000060);
    if (clipped) ui_clip(outer.w ? &outer : NULL);
}

static void ui_paint(UiEl *e, SDL_Rect clip) {
    UiLayers l = ui_layers(e);
    ui_paint_flow(e, clip, &l);
    ui_paint_layers(&l, false, clip);
    free(l.v);
}

static UiEl *ui_hit_layers(const UiLayers *l, bool below, float x, float y) {
    for (int i = l->n - 1; i >= 0; i--) {
        if ((l->v[i]->st.z < 0) != below) continue;
        SDL_Rect r = ui_visible(l->v[i]);
        SDL_Point at = {(int)floorf(x * ui->scale), (int)floorf(y * ui->scale)};
        UiEl *hit = SDL_PointInRect(&at, &r) ? ui_hit(l->v[i], x, y) : NULL;
        if (hit) return hit;
    }
    return NULL;
}

/* the deepest element of e's flow at a window position */
static UiEl *ui_hit_flow(UiEl *e, float x, float y, const UiLayers *layers) {
    /* a pixel that's only partly in it counts too, like in Chromium */
    float px = floorf(x * ui->scale), py = floorf(y * ui->scale);
    bool in = px + 1 > e->ax * ui->scale && px < (e->ax + e->w) * ui->scale && py + 1 > e->ay * ui->scale && py < (e->ay + e->h) * ui->scale;
    if (e->parent && e->st.oy != K_VISIBLE && !in) return NULL;
    if (e->lines) {
        float oy = e->ay - ui_scroll(e);
        for (int i = e->nitems - 1; i >= 0; i--) {
            UiEl *c = e->items[i].kind == I_ATOM && !ui_lifts(e->items[i].el) ? ui_hit(e->items[i].el, x, y) : NULL;
            if (c) return c;
        }
        /* fragments are added as they close, so inner ones come first */
        for (int i = 0; i < e->nfrags; i++) {
            UiFrag *f = &e->frags[i];
            if (x >= e->ax + f->x && x < e->ax + f->x + f->w && y >= oy + f->y && y < oy + f->y + f->h) return f->el;
        }
    } else for (UiEl *c = e->last; c; c = c->prev) {
        UiEl *hit = c->st.display == K_NONE || ui_lifts(c) ? NULL : ui_hit(c, x, y);
        if (hit) return hit;
    }
    UiEl *hit = ui_hit_layers(layers, true, x, y);
    return hit ? hit : in ? e : NULL;
}

/* the topmost element at a window position */
static UiEl *ui_hit(UiEl *e, float x, float y) {
    UiLayers l = ui_layers(e);
    UiEl *hit = ui_hit_layers(&l, false, x, y);
    if (!hit) hit = ui_hit_flow(e, x, y, &l);
    free(l.v);
    return hit;
}

static UiEl *ui_find(UiEl *e, uint64_t key) {
    if (!e || !key) return NULL;
    if (e->tag && e->key == key) return e;
    for (UiEl *c = e->first; c; c = c->next) { UiEl *f = ui_find(c, key); if (f) return f; }
    return NULL;
}

static UiEl *ui_select(const char *who, const char *text);

static UiEl *ui_scroller(const UiEl *e) {
    UiEl *box = ui_box(e);
    while (box && !ui_scrolls(box)) box = ui_box(box);
    return box;
}

/* scrolls just as far as it takes to see the row unui.scroll_to asked for, like
 * scrollIntoView with block: "nearest". returns whether that moved something
 * shortcut: only the closest box that scrolls, not the ones around it */
static bool ui_show_row(void) {
    char *selector = ui->show;
    ui->show = NULL;
    U_LOC(ui->show_file, ui->show_line, ui->show_col);
    UiEl *around = ui_select("unui.scroll_to", selector), *row = NULL;
    const UiTpl *t = around->tpl ? around->tpl->first : NULL;
    while (t && !t->list) t = t->next;
    if (!t) u_panic("unui.scroll_to: there's no u-for directly in %s", selector);
    const UiList *l = ui->lists;
    while (l && !(l->parent == around && l->tpl == t)) l = l->next; /* none for an empty list */
    free(selector);
    if (!l || ui->show_row < 0 || ui->show_row >= l->n) return false;
    UiEl *box = ui_scroller(l->first);
    if (!box) return false;
    float x, y, bx, by, h;
    if (l->keep) {
        y = l->keep->top + (float)(ui->show_row / l->keep->cols) * l->keep->pitch;
        h = l->keep->rowh;
    } else {
        int64_t i = 0;
        for (row = l->first; i < ui->show_row && row->next; row = row->next) i++;
        ui_origin(row, &x, &y);
        ui_origin(box, &bx, &by);
        y -= by;
        h = row->h;
    }
    y -= box->st.bw[0];
    float view = box->parent ? box->h - box->st.bw[0] - box->st.bw[2] : ui->vh, now = ui_scroll(box), next = now;
    if (y + h > now + view) next = y + h - view;
    if (y < next) next = y;
    next = fmaxf(0, fminf(ui_max_scroll(box), next));
    if (next == now) return false;
    ui_keep(box->key, true)->scroll = next;
    return true;
}

/* measures the u-virtual lists after a layout, and finds out whether they have
 * the rows that are in view. mostly they do, the last frame said what to build */
static void ui_measure_lists(void) {
    ui->again = false;
    if (ui->copying) return;
    for (UiList *l = ui->lists; l; l = l->next) {
        UiEl *f = l->first, *s = f->next;
        const UiEl *p = l->parent;
        UiKeep *k = l->keep;
        if (!k) continue;
        if (p->st.display == K_NONE || f->st.display == K_NONE) continue;
        bool flex = p->st.display == K_FLEX, wrap = flex && p->st.dir == K_ROW;
        if (p->lines || f->parent != p || ui_out(f) || (wrap && p->st.wrap != K_WRAP))
            ui_fail(l->tpl->src, l->tpl->at, "u-virtual needs rows below each other: blocks, a flex column or a flex row that wraps");
        int built = l->to - l->from, cols = 1;
        if (wrap) for (UiEl *c = s; cols < built && c && c->y == f->y; c = c->next) cols++;
        if (wrap && cols == built && l->to < l->n) {
            /* all of them fit on one line, so how many would? */
            k->pitch = 0;
            k->probe = built * 2;
            ui->again = true;
            continue;
        }
        bool odd = false;
        for (UiEl *c = f; c && !c->rows && c->tpl == l->tpl; c = c->next) odd |= fabsf(c->h - f->h) > 0.5f;
        if (odd && !k->warned) {
            int line = 1;
            for (const char *c = l->tpl->src->buf; c < l->tpl->at; c++) line += *c == '\n';
            fprintf(stderr, "unui: %s:%d: the rows of a u-virtual list differ in height, they'll jump while scrolling\n", l->tpl->src->file, line);
            k->warned = true;
        }
        UiKeep was = *k;
        k->cols = cols;
        k->rowh = f->h;
        k->mt = flex ? f->mar[0] : f->mt.pos + f->mt.neg;
        k->mb = flex ? f->mar[2] : f->mb.pos + f->mb.neg;
        k->pitch = flex ? f->h + k->mt + k->mb + p->st.rowgap : built > 1 ? s->y - f->y : f->h;
        if (k->pitch < 1) k->pitch = 1;
        const UiEl *box = ui_scroller(f);
        float x, y, bx, by;
        ui_origin(f, &x, &y);
        ui_origin(box, &bx, &by);
        k->top = y - by - (float)(l->from / cols) * k->pitch;
        k->scroller = box ? box->key : 0;
        k->view = box && box->parent ? box->h : ui->vh;
        int from, to;
        ui_rows(k, l->n, box ? ui_scroll(box) : 0, 0, &from, &to);
        if (from < l->from || to > l->to || l->from % cols) ui->again = true;
        /* the room for the others was made with the old measures */
        if (built < l->n && (cols != was.cols || fabsf(k->pitch - was.pitch) + fabsf(k->rowh - was.rowh) + fabsf(k->mt - was.mt) + fabsf(k->mb - was.mb) > 0.01f)) ui->again = true;
    }
}

static void ui_set_focus(UiEl *e);
static bool ui_focusable(const UiEl *e);
/* frames */

static double ui_now(void) { return (double)SDL_GetTicksNS() / 1e6; }

static void ui_measure(void) {
    int w, h;
    SDL_GetWindowSize(ui->win, &w, &h);
    float scale = SDL_GetWindowPixelDensity(ui->win);
    ui->vw = (float)w;
    ui->vh = (float)h;
    ui->scale = scale > 0 ? scale : 1;
}

/* makes a new element tree, the old one goes away once this worked */
static void ui_rebuild(void) {
    UiArena old = ui->frame_mem;
    UiEl *old_root = ui->root;
    volatile UValue old_held = ui_held;
    jmp_buf jb;
    jmp_buf *outer = u_panic_jmp;
    volatile int depth = u_depth;
    ui->frame_mem.head = NULL;
    free(ui->error);
    ui->error = NULL;
    /* the first frame has nothing to fall back to, let that one end the program */
    if (old_root) {
        u_panic_jmp = &jb;
        if (setjmp(jb)) {
            u_panic_jmp = outer;
            u_depth = depth;
            ui_free(&ui->frame_mem);
            ui->frame_mem = old;
            ui->root = old_root;
            ui_held = old_held;
            ui->again = false;
            ui->error = u_panic_text;
            fprintf(stderr, "%s\n", ui->error);
            return;
        }
    }
    double t0 = ui_now();
    ui_held = uv_arrv(u_arr_new(16));
    ui->lists = NULL;
    ui->wants_focus = NULL;
    UiEl *root = ui_append(NULL, ui_tags[0]), *body = ui_append(root, ui_tags[1]);
    /* what's inside hashes on from these. a small number would cancel out against
     * a small position, and 0 means no element */
    root->key = 1469598103934665603ull;
    body->key = ui_hash(root->key, "body", 4);
    ui->root = root;
    ui_build(body, ui->tpl, NULL);
    for (UiEl *e = ui_find(root, ui->hot); e; e = e->parent) e->state |= UI_HOVER;
    for (UiEl *e = ui->active ? ui_find(root, ui->active) : NULL; e; e = e->parent) e->state |= UI_ACTIVE;
    UiEl *f = ui_find(root, ui->focus);
    /* autofocus is for when the element appears, and takes the focus from nobody */
    UiEl *w = ui->wants_focus;
    if (!f && w && ui_focusable(w) && !(old_root && ui_find(old_root, w->key))) ui_set_focus(f = w);
    if (f) f->state |= UI_FOCUS;
    /* a new text from a handler puts the caret at the end, like in a browser */
    UiEl *was = f && f->value && !ui->edited ? ui_find(old_root, f->key) : NULL;
    if (was && was->value && strcmp(was->value, f->value)) ui_caret(f->key, (int)strlen(f->value));
    ui->edited = false;
    double t1 = ui_now();
    ui->lifted = false;
    ui_style(root);
    double t2 = ui_now();
    ui_fixup(root);
    root->laid = false;
    ui_layout(root, ui->vw, ui->vh, ui->vw, -1);
    if (ui->lifted) ui_position(root);
    ui_measure_lists();
    ui->build_ms = t1 - t0;
    ui->style_ms = t2 - t1;
    ui->layout_ms = ui_now() - t2;
    u_panic_jmp = outer;
    ui_free(&old);
    ui_free(&ui->stale);
}

static void ui_draw(void) {
    double t0 = ui_now();
    ui_drawn++;
    ui->undrawn = false;
    ui_pics_take();
    SDL_Rect all = {0, 0, (int)(ui->vw * ui->scale), (int)(ui->vh * ui->scale)};
    ui_place(ui->root, 0, 0);
    if (ui->sel[0].key) ui_mark_selection(NULL);
    /* the canvas takes the background of html, or body's */
    const UiEl *body = ui->root->first;
    uint32_t bg = ui->root->st.bg & 255 ? ui->root->st.bg : body->st.bg;
    SDL_SetRenderDrawColor(ui->ren, 255, 255, 255, 255);
    SDL_RenderClear(ui->ren);
    SDL_SetRenderClipRect(ui->ren, NULL);
    ui_rect(0, 0, (float)all.w, (float)all.h, bg);
    ui_paint(ui->root, all);
    if (ui->error) {
        UiStyle st;
        ui_inherit(&st, NULL);
        st.color = 0xffffffff;
        st.family = "sans-serif";
        st.size = 13;
        ui_rect(0, (float)all.h - 28 * ui->scale, (float)all.w, 28 * ui->scale, 0xb00020ff);
        ui_draw_text(&st, ui->error, (int)strlen(ui->error), 8, ui->vh - 10, 0, 0, 0);
    }
    ui_flush();
    ui_pics_update();
    ui->paint_ms = ui_now() - t0;
    SDL_RenderPresent(ui->ren);
}

/* follows the mouse. returns whether the element under it changed */
static bool ui_hover(void) {
    UiEl *e = ui_hit(ui->root, ui->mx, ui->my);
    while (e && !e->tag) e = e->parent;
    uint64_t key = e ? e->key : 0;
    int kw = e ? e->st.cursor : K_AUTO;
    if (e && kw == K_AUTO && ui_over_text(e)) kw = K_TEXT;
    int c = kw == K_POINTER ? 1 : kw == K_TEXT ? 2 : 0;
    if (c != ui->cursor && ui->cursors[c]) { SDL_SetCursor(ui->cursors[c]); ui->cursor = c; }
    if (key == ui->hot) return false;
    ui->hot = key;
    return true;
}

/* brings the tree up to date with the state, without drawing it */
static void ui_update(void) {
    ui_measure();
    ui_rebuild();
    for (int i = 0; i < 4 && ui->again; i++) ui_rebuild();
    if (ui->show && ui_show_row()) for (int i = 0; i < 4 && (!i || ui->again); i++) ui_rebuild();
    ui_place(ui->root, 0, 0);
    if (ui->moved) {
        /* what's under the mouse can only be known after layout */
        ui->moved = false;
        if (ui->selecting == 1) ui_select_to_mouse();
        if (ui_hover()) { ui_rebuild(); ui_place(ui->root, 0, 0); }
    }
    ui->dirty = false;
    ui->undrawn = true;
}

static void ui_frame(void) {
    ui_update();
    ui_draw();
}

/* loading */

static void ui_retire(UiArena *a) {
    while (a->head) {
        UiChunk *c = a->head;
        a->head = c->next;
        c->next = ui->stale.head;
        ui->stale.head = c;
    }
}

static char *ui_resolve(const char *path) {
    if (*path == '/') return strdup(path);
    USb sb = {0};
    sb_printf(&sb, "%s/%s", ui_dir, path);
    return sb.buf;
}

static UiSrc ui_read(UiArena *a, const char *path, const char *name) {
    FILE *f = ui_open(path);
    if (!f) u_panic("cannot open %s: %s", name, strerror(errno));
    USb sb = {0};
    char buf[8192];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) sb_putn(&sb, buf, n);
    fclose(f);
    char *s = ui_strn(a, sb.buf ? sb.buf : "", sb.len);
    free(sb.buf);
    return (UiSrc){strdup(name), s, s + sb.len};
}

static void ui_load_layout(void) {
    UiArena mem = {0};
    ui->layout_time = ui_mtime(ui->layout_path);
    const char *slash = strrchr(ui->layout_path, '/');
    UiSrc src = ui_read(&mem, ui->layout_path, slash ? slash + 1 : ui->layout_path);
    UiSrc *keep = ui_new(&mem, sizeof *keep);
    *keep = src;
    UiParse p = {keep, src.buf, src.end, &mem};
    int order = 0;
    UiTpl *tpl = ui_nodes(&p, NULL, &order);
    ui_retire(&ui->layout_mem);
    ui->layout_mem = mem;
    ui->tpl = tpl;
}

static void ui_load_style(void) {
    UiArena mem = {0};
    UiRule *rules = NULL;
    UiSrc *defaults = ui_new(&mem, sizeof *defaults), *src = ui_new(&mem, sizeof *src);
    *defaults = (UiSrc){"defaults", ui_defaults, ui_defaults + sizeof ui_defaults - 1};
    ui_rules(defaults, &mem, &rules, 0);
    if (ui->style_path) {
        ui->style_time = ui_mtime(ui->style_path);
        const char *slash = strrchr(ui->style_path, '/');
        *src = ui_read(&mem, ui->style_path, slash ? slash + 1 : ui->style_path);
        ui_rules(src, &mem, &rules, 1000000);
    }
    ui_retire(&ui->style_mem);
    ui->style_mem = mem;
    ui->rules = rules;
}

/* picks up saved files. a broken one shows its error and the old one stays */
static void ui_reload(void) {
    int64_t layout = ui_mtime(ui->layout_path), style = ui_mtime(ui->style_path);
    bool new_layout = layout && layout != ui->layout_time, new_style = style && style != ui->style_time;
    if (!new_layout && !new_style) return;
    jmp_buf jb;
    jmp_buf *outer = u_panic_jmp;
    u_panic_jmp = &jb;
    if (setjmp(jb)) {
        u_panic_jmp = outer;
        free(ui->error);
        ui->error = u_panic_text;
        fprintf(stderr, "%s\n", ui->error);
        ui_draw();
        return;
    }
    if (new_layout) ui_load_layout();
    if (new_style) ui_load_style();
    u_panic_jmp = outer;
    ui->dirty = true;
}

/* events */

static void ui_set_state(UValue next, const char *what) {
    bool ok = next.tag == ui_state.tag && (next.tag != U_STRUCT || next.as.st->def == ui_state.as.st->def);
    if (!ok) u_panic("%s must return the next state, a %s, got %s", what, u_type_name(ui_state), u_type_name(next));
    ui_state = next;
    ui->dirty = true;
}

/* onclick="add" calls add(state), onclick="remove(i)" calls remove(state, i) */
static void ui_fire(const UiEl *e, UiExpr *x) {
    UiSrc *src = e->tpl->src;
    UValue argv[9], fn = ui_eval(src, x->kind == X_CALL ? x->l : x, e->env);
    int n = 1;
    if (x->kind == X_CALL)
        for (UiExpr *a = x->r; a; a = a->next) { argv[n] = ui_eval(src, a, e->env); u_escape(argv[n++]); }
    u_escape(ui_state);
    argv[0] = ui_state;
    ui_loc(src, x->at);
    UValue next = u_call(fn, n, argv);
    ui_loc(src, x->at);
    ui_set_state(next, "a handler");
}

static void ui_submit(UiEl *e) {
    for (; e; e = e->parent) if (e->tpl && e->tpl->submit) { ui_fire(e, e->tpl->submit); return; }
}

static void ui_set_focus(UiEl *e) {
    uint64_t key = e ? e->key : 0;
    if (key == ui->focus) return;
    ui->focus = key;
    ui->dirty = true;
    if (e && ui_is(e, "input")) { SDL_StartTextInput(ui->win); ui_caret(key, (int)strlen(e->value)); ui_keep(key, true)->shift = 0; ui->sel[0].key = ui->sel[1].key = 0; }
    else SDL_StopTextInput(ui->win);
}

static bool ui_focusable(const UiEl *e) { return (ui_is(e, "input") || ui_is(e, "button")) && !(e->state & UI_DISABLED); }

static void ui_click(UiEl *e) {
    for (UiEl *p = e; p; p = p->parent) {
        if (p->state & UI_DISABLED) return;
        if (p->tpl && p->tpl->click) { ui_fire(p, p->tpl->click); break; }
    }
    for (; e; e = e->parent)
        if (ui_is(e, "button")) { if (!e->tpl->type || !strcmp(e->tpl->type, "submit")) ui_submit(e); return; }
}

static void ui_push_undo(UiKeep *k, int redo, const char *text) {
    size_t len = strlen(text);
    UiUndo *u = u_xalloc(sizeof *u + len + 1);
    *u = (UiUndo){k->undo[redo], k->caret, k->anchor};
    memcpy(u->text, text, len + 1);
    k->undo[redo] = u;
}

static void ui_drop_undo(UiUndo **at) {
    for (UiUndo *u = *at, *next; u; u = next) { next = u->next; free(u); }
    *at = NULL;
}

/* gives u-model the new text */
static void ui_write(UiEl *e, const char *text) {
    size_t len = strlen(text);
    USb sb = {0};
    sb_putn(&sb, text, len);
    ui_keep(e->key, true)->now = ui_hash(1, text, len);
    UiSrc *src = e->tpl->src;
    UStep steps[8];
    int n = 8;
    UiExpr *x = e->tpl->model;
    for (; x->kind != X_NAME; x = x->l) {
        steps[--n] = x->kind == X_FIELD ? (UStep){x->text, {0}} : (UStep){NULL, ui_eval(src, x->r, e->env)};
    }
    steps[--n] = (UStep){x->text, {0}};
    ui_loc(src, x->at);
    UValue v = uv_sb_value(&sb);
    ui->edited = true;
    ui_set_state(u_with_path(ui_state, 8 - n, steps + n, v), "u-model");
    if (e->tpl->input) ui_fire(e, e->tpl->input);
}

/* replaces a part of the text. kind says what can go on as one step of undo */
static void ui_edit(UiEl *e, int from, int to, const char *text, int kind) {
    if (!e->tpl->model) return;
    UiKeep *k = ui_keep(e->key, true);
    if (k->now != ui_hash(1, e->value, strlen(e->value))) { ui_drop_undo(&k->undo[0]); k->last = E_OTHER; }
    ui_drop_undo(&k->undo[1]);
    if (k->last == E_OTHER || kind == E_OTHER || (kind == E_DELETE && k->last == E_TYPE)) {
        ui_push_undo(k, 0, e->value);
        /* shortcut: every step is a copy of the text, a hundred of them are kept */
        UiUndo **at = &k->undo[0];
        for (int i = 0; i < 100 && *at; i++) at = &(*at)->next;
        ui_drop_undo(at);
    }
    USb sb = {0};
    sb_putn(&sb, e->value, (size_t)from);
    sb_puts(&sb, text);
    sb_puts(&sb, e->value + to);
    ui_caret(e->key, from + (int)strlen(text));
    k->last = kind;
    ui_write(e, sb.buf ? sb.buf : "");
    free(sb.buf);
}

static void ui_undo(UiEl *e, int redo) {
    UiKeep *k = ui_keep(e->key, true);
    UiUndo *u = k->undo[redo];
    if (!e->tpl->model || !u || k->now != ui_hash(1, e->value, strlen(e->value))) return;
    ui_push_undo(k, !redo, e->value);
    k->undo[redo] = u->next;
    k->caret = u->caret;
    k->anchor = u->anchor;
    k->last = E_OTHER;
    ui_write(e, u->text);
    free(u);
}

/* shortcut: line breaks become spaces, inputs have one line */
static void ui_paste(UiEl *e, char *clip) {
    int from, to;
    ui_selected(e, &from, &to);
    if (clip) for (char *p = clip; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    if (clip && *clip) ui_edit(e, from, to, clip, E_OTHER);
    SDL_free(clip);
}

static UiEl *ui_next_focus(UiEl *e, bool *found) {
    if (ui_focusable(e) && e->st.display != K_NONE) {
        if (*found) return e;
        if (e->key == ui->focus) *found = true;
    }
    for (UiEl *c = e->first; c; c = c->next) { UiEl *f = ui_next_focus(c, found); if (f) return f; }
    return NULL;
}

typedef struct { SDL_Keycode key, typed; int mods; bool altgr; } UiPress; /* typed: the character the layout makes of it */

static bool ui_presses(const UiShortcut *k, const UiPress *p) {
    if (k->mods == p->mods && !p->altgr && (k->key == p->key || (k->also && k->also == p->key))) return true;
    /* ? or @ need shift or AltGr on some layouts, so what counts is the character */
    bool plain = k->key <= ' ' || k->key == SDLK_DELETE || k->key & SDLK_SCANCODE_MASK || ui_digit((char)k->key) || (k->key >= 'a' && k->key <= 'z');
    return !plain && k->key == p->typed && (k->mods | UI_SHIFT) == (p->mods | UI_SHIFT);
}

static UiShortcut *ui_on_key(const UiEl *e, const UiPress *p, bool window) {
    if (!e->tpl || e->state & UI_DISABLED) return NULL;
    for (UiShortcut *k = e->tpl->keys; k; k = k->next) if (k->window == window && ui_presses(k, p)) return k;
    return NULL;
}

/* the last element with a .window handler for the key: a dialog comes after what it covers */
static UiEl *ui_on_window_key(UiEl *e, const UiPress *p) {
    for (UiEl *c = e->last; c; c = c->prev) { UiEl *f = ui_on_window_key(c, p); if (f) return f; }
    return ui_on_key(e, p, true) ? e : NULL;
}

/* a press runs one handler, the closest one around the focus or else one for
 * the window. what the key does by itself still happens after it, unless
 * the handler has .prevent */
static void ui_key(SDL_Keycode key, SDL_Keycode typed, SDL_Keymod mod) {
    bool ctrl = mod & SDL_KMOD_CTRL;
    int mods = (ctrl ? UI_CTRL : 0) | (mod & SDL_KMOD_SHIFT ? UI_SHIFT : 0) | (mod & SDL_KMOD_ALT ? UI_ALT : 0) | (mod & SDL_KMOD_GUI ? UI_META : 0);
    UiPress press = {key, typed, mods, mod & SDL_KMOD_MODE};
    UiEl *e = ui_find(ui->root, ui->focus), *on = e;
    ui->no_text = false;
    while (on && !ui_on_key(on, &press, false)) on = on->parent;
    bool window = !on;
    if (window) on = ui_on_window_key(ui->root, &press);
    if (on) {
        const UiShortcut *k = ui_on_key(on, &press, window);
        ui->no_text = k->prevent;
        ui_fire(on, k->x);
        if (k->prevent) return;
        ui_rebuild(); /* an edit below starts from the new state */
        e = ui_find(ui->root, ui->focus);
    }
    if (key == SDLK_TAB) {
        bool found = !e;
        UiEl *next = ui_next_focus(ui->root, &found);
        if (!next) { found = true; next = ui_next_focus(ui->root, &found); }
        ui_set_focus(next);
        /* Tab selects what's in an input */
        if (next && ui_is(next, "input")) ui_keep(next->key, true)->anchor = 0;
        return;
    }
    if (ctrl && (key == SDLK_C || (key == SDLK_X && e && ui_is(e, "input")))) {
        char *text = ui_selection();
        if (text) SDL_SetClipboardText(text);
        if (!text || key == SDLK_C) { free(text); return; }
        free(text);
    }
    if (ctrl && key == SDLK_A && !(e && ui_is(e, "input"))) { ui->sel[0].key = UI_START; ui->sel[1].key = UI_END; ui->dirty = true; ui_copy_primary(); return; }
    if (!e) return;
    if (ui_is(e, "button")) { if (key == SDLK_RETURN || key == SDLK_SPACE) ui_click(e); return; }
    int from, to;
    UiKeep *k = ui_selected(e, &from, &to);
    int len = (int)strlen(e->value), c = k->caret, prev = c, next = c;
    bool shift = mod & SDL_KMOD_SHIFT, any = from < to;
    while (prev > 0 && ((unsigned char)e->value[--prev] & 0xC0) == 0x80) {}
    if (next < len) do next++; while (next < len && ((unsigned char)e->value[next] & 0xC0) == 0x80);
    if (ctrl) { prev = ui_word_left(e->value, c); next = ui_word_right(e->value, len, c); }
    if (!any && key == SDLK_BACKSPACE) from = prev;
    if (!any && key == SDLK_DELETE) to = next;
    switch (key) {
    case SDLK_RETURN: case SDLK_KP_ENTER: ui_submit(e); return;
    case SDLK_BACKSPACE: case SDLK_DELETE: if (from < to) ui_edit(e, from, to, "", E_DELETE); return;
    case SDLK_X: if (ctrl && any) ui_edit(e, from, to, "", E_OTHER); return;
    case SDLK_Z: if (ctrl) ui_undo(e, shift); return;
    case SDLK_Y: if (ctrl) ui_undo(e, 1); return;
    case SDLK_A: if (!ctrl) return; k->anchor = 0; k->caret = len; k->last = E_OTHER; ui->dirty = true; ui_copy_primary(); return;
    /* without shift the arrows go to the end of what's selected */
    case SDLK_LEFT: k->caret = any && !shift && !ctrl ? from : prev; break;
    case SDLK_RIGHT: k->caret = any && !shift && !ctrl ? to : next; break;
    case SDLK_HOME: k->caret = 0; break;
    case SDLK_END: k->caret = len; break;
    case SDLK_V: if (ctrl) ui_paste(e, SDL_GetClipboardText()); return;
    default: return;
    }
    if (!shift) k->anchor = k->caret;
    k->last = E_OTHER;
    ui->dirty = true;
    if (shift) ui_copy_primary();
}

/* moves the held scroll bar to the mouse */
static void ui_drag(void) {
    UiEl *e = ui_find(ui->root, ui->dragged);
    UiBar b;
    if (!e || !ui_bar(e, &b) || b.view <= b.thumb) return;
    ui_keep(e->key, true)->scroll = fmaxf(0, fminf(b.most, (ui->my - ui->drag_at - b.top) / (b.view - b.thumb) * b.most));
    ui->dirty = true;
}

/* takes hold of a scroll bar under the mouse. next to the thumb it jumps there */
static bool ui_grab(void) {
    for (UiEl *e = ui_hit(ui->root, ui->mx, ui->my); e; e = e->parent) {
        UiBar b;
        if (!ui_bar(e, &b) || ui->mx < b.right - 11 || ui->mx >= b.right) continue;
        float at = ui->my - b.top - b.thumb_at;
        ui->dragged = e->key;
        ui->drag_at = at >= 0 && at < b.thumb ? at : b.thumb / 2;
        ui_drag();
        return true;
    }
    return false;
}

static void ui_event(const SDL_Event *ev) {
    switch (ev->type) {
    case SDL_EVENT_QUIT: case SDL_EVENT_WINDOW_CLOSE_REQUESTED: ui->quit = true; break;
    case SDL_EVENT_WINDOW_RESIZED: case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: case SDL_EVENT_WINDOW_EXPOSED: ui->dirty = true; break;
    case SDL_EVENT_MOUSE_MOTION:
        ui->mx = ev->motion.x;
        ui->my = ev->motion.y;
        if (ui->dragged) ui_drag();
        else if (ui->selecting) ui_select_to_mouse();
        else if (ui_hover()) ui->dirty = true;
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        ui->outside = ui->selecting || ui->dragged;
        if (ui->outside) break;
        ui->mx = ui->my = -1;
        if (ui_hover()) ui->dirty = true;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (ev->button.button == SDL_BUTTON_MIDDLE && ev->type == SDL_EVENT_MOUSE_BUTTON_UP) {
            ui->mx = ev->button.x;
            ui->my = ev->button.y;
            UiEl *e = ui_hit(ui->root, ui->mx, ui->my);
            while (e && !ui_focusable(e)) e = e->parent;
            if (!e || !ui_is(e, "input")) break;
            ui_set_focus(e);
            ui_select_start(e, 1, false);
            ui->selecting = 0;
            ui_paste(e, SDL_GetPrimarySelectionText());
        }
        if (ev->button.button != SDL_BUTTON_LEFT) break;
        ui->mx = ev->button.x;
        ui->my = ev->button.y;
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_UP && ui->dragged) { ui->dragged = 0; ui->outside = false; ui->moved = ui->dirty = true; break; }
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN && ui_grab()) break;
        ui_hover();
        ui->dirty = true;
        UiEl *e = ui_find(ui->root, ui->hot);
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            ui->active = ui->hot;
            UiEl *under = e;
            while (e && !ui_focusable(e)) e = e->parent;
            ui_set_focus(e);
            /* the click after a triple click is a single one again */
            ui_select_start(e ? e : under, ev->button.clicks ? (ev->button.clicks - 1) % 3 + 1 : 1, SDL_GetModState() & SDL_KMOD_SHIFT);
        } else {
            bool same = ui->active == ui->hot;
            ui->active = 0;
            bool selected = ui->selecting;
            ui->outside = false;
            ui->selecting = 0;
            if (same && e) ui_click(e);
            ui->moved = true;
            if (selected) ui_copy_primary();
        }
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        float d = ev->wheel.y * 60;
        for (UiEl *e = ui_hit(ui->root, ui->mx, ui->my); e; e = e->parent) {
            float now = ui_scroll(e), next = fmaxf(0, fminf(ui_scrolls(e) ? ui_max_scroll(e) : 0, now - d));
            if (next == now) continue;
            ui_keep(e->key, true)->scroll = next;
            ui->dirty = ui->moved = true;
            break;
        }
        break;
    }
    case SDL_EVENT_TEXT_INPUT: {
        UiEl *e = ui_find(ui->root, ui->focus);
        if (ui->no_text || !e || !ui_is(e, "input")) break;
        int from, to;
        ui_selected(e, &from, &to);
        ui_edit(e, from, to, ev->text.text, E_TYPE);
        break;
    }
    case SDL_EVENT_KEY_DOWN: 
        ui_key(ev->key.key, SDL_GetKeyFromScancode(ev->key.scancode, ev->key.mod & (SDL_KMOD_SHIFT | SDL_KMOD_MODE), false), ev->key.mod);
        break;
    default: break;
    }
}

/*
 * collects garbage while nobody waits for a frame, so that a collection rarely
 * has to run in the middle of one. idle: nothing happened for a while
 */
static void ui_gc(bool idle) {
    if (u_gc_allocated >= u_gc_threshold / (idle ? 8 : 2) && !SDL_PollEvent(NULL)) u_gc_collect();
}

/*
 * background work
 *
 * unui.start runs a function on a thread of its own. threads share no Unda
 * values: a new one starts with copies of the argument and of the variables
 * the function uses, has its own heap and GC, and its result is copied back.
 * so there are no data races and no collection waits for another thread.
 *
 * a copy is made while the thread it's taken from waits on a semaphore
 */

/* what a copied block holds */
typedef enum { C_BYTES, C_VALUES, C_ARR, C_MAP, C_FN, C_MOD, C_RES, C_STRUCT, C_BUF, C_FRAME } UiCopyKind;
typedef struct { const void *from; void *to; bool buf; } UiCopied;
typedef struct {
    UiCopied *seen; /* hash table, keeps sharing and cycles as they are */
    size_t nseen, cap;
    struct { void *p; UiCopyKind kind; } *work;
    size_t nwork, capwork;
    bool move; /* mem buffers change owner instead of getting copied */
    const UGcRoot *globals; /* where the variables that functions use get copied from */
} UiCopy;

/* the variables each function uses, emitted by the compiler: a GC root and a slot in it */
typedef struct { int root, slot; } UiGlobal;
typedef struct { UCode code; int n; const UiGlobal *globals; } UiFnGlobals;
static const UiFnGlobals *ui_globals;
static size_t ui_roots = 0; /* how many GC roots are the program's, they come first */
static U_TLS bool ui_background = false;

static UiCopied *ui_copied(UiCopy *c, const void *p) {
    size_t i = ((uintptr_t)p >> 3) * 0x9E3779B97F4A7C15ull & (c->cap - 1);
    while (c->seen[i].from && c->seen[i].from != p) i = (i + 1) & (c->cap - 1);
    return &c->seen[i];
}

static void ui_copy_note(UiCopy *c, const void *from, void *to, bool buf) {
    if (c->nseen * 2 >= c->cap) {
        UiCopied *old = c->seen;
        size_t n = c->cap;
        c->cap = n ? n * 2 : 1024;
        c->seen = u_xalloc(c->cap * sizeof *c->seen);
        for (size_t i = 0; i < n; i++) if (old[i].from) *ui_copied(c, old[i].from) = old[i];
        free(old);
    }
    *ui_copied(c, from) = (UiCopied){from, to, buf};
    c->nseen++;
}

/* copies one GC block, what it points to follows in ui_copy_rest */
static void *ui_copy_block(UiCopy *c, const void *p, UiCopyKind kind) {
    if (!p) return NULL;
    UiCopied *done = ui_copied(c, p);
    if (done->from) return done->to;
    size_t size = U_GC_HEADER(p)->size;
    void *to = u_alloc(size);
    memcpy(to, p, size);
    ui_copy_note(c, p, to, kind == C_BUF);
    if (kind == C_BYTES) return to;
    if (kind == C_BUF) {
        UBuf *b = to, *old = (UBuf *)p;
        if (b->freed) return to;
        if (c->move) { old->data = NULL; old->freed = true; return to; }
        b->data = u_xalloc(b->size);
        if (b->size) memcpy(b->data, old->data, b->size);
    }
    if (c->nwork == c->capwork) {
        c->capwork = c->capwork ? c->capwork * 2 : 1024;
        c->work = u_xrealloc(c->work, c->capwork * sizeof *c->work);
    }
    c->work[c->nwork].p = to;
    c->work[c->nwork++].kind = kind;
    return to;
}

static UValue ui_copy_value(UiCopy *c, UValue v) {
    UiCopyKind kind;
    switch (v.tag) {
    case U_STR: kind = C_BYTES; break;
    case U_ARR: kind = C_ARR; break;
    case U_MAP: kind = C_MAP; break;
    case U_FN: case U_BUILTIN: kind = C_FN; break;
    case U_MOD: kind = C_MOD; break;
    case U_RES: kind = C_RES; break;
    case U_STRUCT: kind = C_STRUCT; break;
    case U_BUF: kind = C_BUF; break;
    default: return v; /* no pointer, or one the program looks after */
    }
    v.as.p = ui_copy_block(c, v.as.p, kind);
    return v;
}

static void ui_copy_rest(UiCopy *c) {
    while (c->nwork) {
        void *p = c->work[--c->nwork].p;
        UValue *values = NULL;
        size_t n = 0;
        switch (c->work[c->nwork].kind) {
        case C_VALUES: values = p; n = U_GC_HEADER(p)->size / sizeof(UValue); break;
        case C_ARR: ((UArr *)p)->items = ui_copy_block(c, ((UArr *)p)->items, C_VALUES); break;
        case C_MAP:
            ((UMap *)p)->entries = ui_copy_block(c, ((UMap *)p)->entries, C_VALUES);
            ((UMap *)p)->index = ui_copy_block(c, ((UMap *)p)->index, C_BYTES);
            break;
        case C_FN:
            ((UFn *)p)->env = ui_copy_block(c, ((UFn *)p)->env, C_FRAME);
            for (const UiFnGlobals *f = c->globals ? ui_globals : NULL; f && f->code; f++) {
                if (f->code != ((UFn *)p)->code) continue;
                for (int i = 0; i < f->n; i++) {
                    UiGlobal g = f->globals[i];
                    ((UValue *)u_gc_roots[g.root].start)[g.slot] = ui_copy_value(c, ((UValue *)c->globals[g.root].start)[g.slot]);
                }
                break;
            }
            break;
        case C_FRAME:
            ((UFrame *)p)->parent = ui_copy_block(c, ((UFrame *)p)->parent, C_FRAME);
            ((UFrame *)p)->slots = ui_copy_block(c, ((UFrame *)p)->slots, C_VALUES);
            break;
        case C_MOD:
            ((UMod *)p)->names = ui_copy_block(c, ((UMod *)p)->names, C_BYTES);
            ((UMod *)p)->values = ui_copy_block(c, ((UMod *)p)->values, C_VALUES);
            break;
        case C_RES: values = &((URes *)p)->v; n = 1; break;
        case C_STRUCT: values = ((UStruct *)p)->fields; n = (size_t)((UStruct *)p)->def->n; break;
        case C_BUF: case C_BYTES: break;
        }
        for (size_t i = 0; i < n; i++) values[i] = ui_copy_value(c, values[i]);
    }
}

/* starts a copy from the thread with these roots. module frames are static,
 * each thread has its own already */
static void ui_copy_begin(UiCopy *c, const UGcRoot *roots) {
    u_gc_enabled = false; /* half a copy isn't reachable from anywhere */
    for (size_t i = 0; i < ui_roots; i++) if (roots[i].frame) ui_copy_note(c, roots[i].frame, u_gc_roots[i].frame, false);
}

static void ui_copy_end(UiCopy *c) {
    ui_copy_rest(c);
    free(c->work);
    u_gc_enabled = true;
}

typedef struct UiJob {
    struct UiJob *next;
    const UGcRoot *roots; /* of the thread value belongs to */
    UValue fn, value; /* value: the argument, then the result */
    sem_t started, taken; /* the thread has copied the argument, the window the result */
    char *handler;
    const char *file; /* where unui.start was called */
    int line, col;
} UiJob;

static pthread_mutex_t ui_lock = PTHREAD_MUTEX_INITIALIZER;
static UiJob *ui_done = NULL, **ui_done_tail = &ui_done; /* finished, oldest first */
static bool ui_closed = false;

static void ui_wait(sem_t *s) { while (sem_wait(s) != 0 && errno == EINTR) {} }

/* not inlined for the same reason as u_program_main */
__attribute__((noinline)) static void ui_job_run(UiJob *job) {
    UiCopy c = {.globals = job->roots};
    ui_copy_begin(&c, job->roots);
    u_gc_add_root(&job->fn, sizeof job->fn);
    u_gc_add_root(&job->value, sizeof job->value);
    job->fn = ui_copy_value(&c, job->fn);
    job->value = ui_copy_value(&c, job->value);
    ui_copy_end(&c);
    job->roots = u_gc_roots;
    U_LOC(job->file, job->line, job->col);
    sem_post(&job->started);

    jmp_buf jb;
    u_panic_jmp = &jb;
    if (setjmp(jb)) job->value = uv_result(false, uv_cstr(u_panic_text));
    else {
        UValue arg = job->value, got = u_call(job->fn, 1, &arg);
        job->value = got.tag == U_RES ? got : uv_result(true, got);
    }
    u_panic_jmp = NULL;
    u_escape(job->value.as.r->v);

    pthread_mutex_lock(&ui_lock);
    bool closed = ui_closed;
    if (!closed) {
        *ui_done_tail = job;
        ui_done_tail = &job->next;
        SDL_Event wake = {.type = SDL_EVENT_USER};
        SDL_PushEvent(&wake);
    }
    pthread_mutex_unlock(&ui_lock);
    if (!closed) ui_wait(&job->taken);

    /* copies of the program's mem buffers die with the thread */
    for (size_t i = 0; i < c.cap; i++)
        if (c.seen[i].from && c.seen[i].buf && !((UBuf *)c.seen[i].to)->freed) free(((UBuf *)c.seen[i].to)->data);
    free(c.seen);
}

static void *ui_job_thread(void *arg) {
    UiJob *job = arg;
    volatile char top = 0;
    ui_background = true;
    u_thread_init((char *)&top);
    ui_job_run(job);
    for (size_t i = 0; i < u_gc_count; i++) free(U_GC_HEADER(u_gc_blocks[i]));
    free(u_gc_blocks);
    free(u_gc_work);
    free(u_gc_roots);
    free(u_panic_text);
    sem_destroy(&job->started);
    sem_destroy(&job->taken);
    free(job->handler);
    free(job);
    return NULL;
}

static UValue ui_handler(const char *name) {
    int64_t at = u_map_find(ui->handlers.as.m, uv_cstr(name));
    if (at < 0) u_panic("unui.start: no handler is called \"%s\"", name);
    return ui->handlers.as.m->entries[at].value;
}

/* hands the results that came in to their handlers */
static void ui_results(void) {
    for (;;) {
        pthread_mutex_lock(&ui_lock);
        UiJob *job = ui_done;
        if (job && !(ui_done = job->next)) ui_done_tail = &ui_done;
        pthread_mutex_unlock(&ui_lock);
        if (!job) return;
        ui->running--;
        UiCopy c = {.move = true};
        ui_copy_begin(&c, job->roots);
        UValue argv[2] = {ui_state, ui_copy_value(&c, job->value)};
        ui_copy_end(&c);
        free(c.seen);
        const char *file = job->file;
        int line = job->line, col = job->col;
        U_LOC(file, line, col);
        UValue fn = ui_handler(job->handler);
        sem_post(&job->taken); /* the thread frees the job */
        u_escape(ui_state);
        UValue next = u_call(fn, 2, argv);
        U_LOC(file, line, col);
        ui_set_state(next, "a handler");
    }
}

/* runs until the window closes, or for ms milliseconds */
/* SDL stops sending moves and the release once the mouse left the window, so
 * that has to be asked for */
static void ui_follow_outside(void) {
    float x, y;
    int wx, wy;
    SDL_MouseButtonFlags down = SDL_GetGlobalMouseState(&x, &y);
    SDL_GetWindowPosition(ui->win, &wx, &wy);
    SDL_Event ev = {0};
    if (down & SDL_BUTTON_LMASK) {
        ev.type = SDL_EVENT_MOUSE_MOTION;
        ev.motion.x = x - (float)wx;
        ev.motion.y = y - (float)wy;
        if (ev.motion.x == ui->mx && ev.motion.y == ui->my) return;
    } else {
        ui->outside = false;
        ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
        ev.button.button = SDL_BUTTON_LEFT;
        ev.button.x = x - (float)wx;
        ev.button.y = y - (float)wy;
    }
    ui_event(&ev);
}

static void ui_loop(double ms) {
    double end = ui_now() + ms;
    while (!ui->quit && (ms < 0 || ui_now() < end)) {
        SDL_Event ev;
        /* shortcut: checks the files ten times a second, use inotify if idle wakeups matter */
        bool idle = !SDL_WaitEventTimeout(&ev, ui->selecting || ui->outside ? 16 : 100);
        /* showing a frame can wait for the screen, 16 ms at 60 Hz, and a mouse
         * moves up to a thousand times a second. so everything that's waiting is
         * handled before the next frame, and of moves only the last one counts */
        double start = ui_now();
        for (bool more = !idle; more && !ui->quit; more = ui_now() - start < 8 && SDL_PollEvent(&ev)) {
            SDL_Event next;
            while (ev.type == SDL_EVENT_MOUSE_MOTION && SDL_PeepEvents(&next, 1, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) == 1
                   && next.type == SDL_EVENT_MOUSE_MOTION) SDL_PollEvent(&ev);
            if (ui->dirty) ui_update();
            ui_event(&ev);
        }
        if (ui->outside) ui_follow_outside();
        if (ui->selecting) ui_select_scroll();
        if (ui_pics_take()) ui->dirty = true;
        ui_results();
        ui_reload();
        if (ui->dirty) ui_update();
        if (ui->undrawn) ui_draw();
        ui_gc(idle);
    }
}

/*
 * UNDA_UI_SCRIPT drives a window without a person, for tests and benchmarks.
 * commands are separated by ; and the window closes at the end:
 *   click SEL, press X Y CLICKS [shift], mouse down|move|up|middle X Y [CLICKS], moves X1 X2 Y (400 moves that wait in line like real ones, prints how many frames they took), drag X1 Y1 X2 Y2, selection (prints it), type TEXT, key [ctrl+][shift+][alt+][meta+]NAME, scroll SEL PX, wait MS, jobs (waits for
 *   background work), dump, shot FILE, bench N SEL
 */
static UiEl *ui_query(UiEl *e, const UiCompound *sel) {
    if (ui_matches(e, sel)) return e;
    for (UiEl *c = e->first; c; c = c->next) { UiEl *f = ui_query(c, sel); if (f) return f; }
    return NULL;
}

static UiEl *ui_select(const char *who, const char *text) {
    UiSrc src = {who, text, text + strlen(text)};
    UiParse p = {&src, src.buf, src.end, &ui->frame_mem};
    int weight;
    UiEl *e = ui_query(ui->root, ui_selector(&p, &weight));
    if (!e) u_panic("%s: nothing matches %s", who, text);
    return e;
}

static void ui_dump(const UiEl *e, int depth) {
    if (e->st.display == K_NONE) return;
    if (e->tag && strcmp(e->tag, "br")) {
        printf("%*s%s%s%s %.2f %.2f %.2f %.2f", depth * 2, "", e->tag, e->id ? "#" : "", e->id ? e->id : "", (double)e->ax, (double)e->ay, (double)e->w, (double)e->h);
        if (e->value) printf(" \"%s\"", e->value);
        printf("\n");
        depth++;
    }
    for (const UiEl *c = e->first; c; c = c->next) ui_dump(c, depth);
}

static int ui_cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static int ui_count(const UiEl *e) {
    int n = e->tag != NULL;
    for (const UiEl *c = e->first; c; c = c->next) n += ui_count(c);
    return n;
}

static void ui_bench(int n, const char *sel) {
    double *ms = u_xalloc((size_t)n * sizeof *ms), sum[5] = {0};
    size_t during = 0, after = 0;
    u_gc_worst = 0;
    for (int i = 0; i < n; i++) {
        size_t c0 = u_gc_collections;
        double t0 = ui_now();
        ui_click(ui_select("UNDA_UI_SCRIPT", sel));
        double t1 = ui_now();
        ui_frame();
        ms[i] = ui_now() - t0;
        size_t c1 = u_gc_collections;
        ui_gc(false);
        during += c1 - c0;
        after += u_gc_collections - c1;
        double part[5] = {t1 - t0, ui->build_ms, ui->style_ms, ui->layout_ms, ui->paint_ms};
        for (int k = 0; k < 5; k++) sum[k] += part[k] / n;
    }
    qsort(ms, (size_t)n, sizeof *ms, ui_cmp_double);
    printf("%d elements, %d frames: median %.2f ms, p99 %.2f ms, worst %.2f ms\n", ui_count(ui->root), n, ms[n / 2], ms[n * 99 / 100], ms[n - 1]);
    printf("handler %.2f, build %.2f, style %.2f, layout %.2f, paint %.2f ms on average\n", sum[0], sum[1], sum[2], sum[3], sum[4]);
    printf("collections: %zu during a frame, %zu after one, longest pause %.2f ms\n", during, after, (double)u_gc_worst / 1e6);
    free(ms);
}

static void ui_script(char *text) {
    for (char *cmd, *rest = text; (cmd = strsep(&rest, ";"));) {
        while (*cmd == ' ' || *cmd == '\n') cmd++;
        char *arg = strchr(cmd, ' ');
        if (arg) *arg++ = 0;
        else arg = cmd + strlen(cmd);
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {}
        if (!*cmd) continue;
        if (!strcmp(cmd, "click")) {
            UiEl *e = ui_select("UNDA_UI_SCRIPT", arg);
            ui->mx = e->ax + e->w / 2;
            ui->my = e->ay + e->h / 2;
            for (int up = 0; up < 2; up++) {
                memset(&ev, 0, sizeof ev);
                ev.type = up ? SDL_EVENT_MOUSE_BUTTON_UP : SDL_EVENT_MOUSE_BUTTON_DOWN;
                ev.button.button = SDL_BUTTON_LEFT;
                ev.button.x = ui->mx;
                ev.button.y = ui->my;
                ui_event(&ev);
                ui_frame();
            }
        } else if (!strcmp(cmd, "press")) {
            float x = 0, y = 0;
            int clicks = 1;
            sscanf(arg, "%f %f %d", &x, &y, &clicks);
            SDL_SetModState(strstr(arg, "shift") ? SDL_KMOD_LSHIFT : SDL_KMOD_NONE);
            for (int i = 0; i < clicks * 2; i++) {
                memset(&ev, 0, sizeof ev);
                ev.type = i % 2 ? SDL_EVENT_MOUSE_BUTTON_UP : SDL_EVENT_MOUSE_BUTTON_DOWN;
                ev.button.button = SDL_BUTTON_LEFT;
                ev.button.clicks = (Uint8)(i / 2 + 1);
                ev.button.x = x;
                ev.button.y = y;
                ui_event(&ev);
                ui_frame();
            }
        } else if (!strcmp(cmd, "mouse")) {
            char what[8] = "";
            float x = 0, y = 0;
            int clicks = 1;
            sscanf(arg, "%7s %f %f %d", what, &x, &y, &clicks);
            memset(&ev, 0, sizeof ev);
            ev.type = !strcmp(what, "move") ? SDL_EVENT_MOUSE_MOTION : !strcmp(what, "down") ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
            if (ev.type == SDL_EVENT_MOUSE_MOTION) { ev.motion.x = x; ev.motion.y = y; }
            else { ev.button.button = *what == 'm' ? SDL_BUTTON_MIDDLE : SDL_BUTTON_LEFT; ev.button.clicks = (Uint8)clicks; ev.button.x = x; ev.button.y = y; }
            ui_event(&ev);
        } else if (!strcmp(cmd, "moves")) {
            float from = 0, to = 0, y = 0;
            sscanf(arg, "%f %f %f", &from, &to, &y);
            for (int i = 1; i <= 400; i++) {
                memset(&ev, 0, sizeof ev);
                ev.type = SDL_EVENT_MOUSE_MOTION;
                ev.motion.x = from + (to - from) * (float)i / 400;
                ev.motion.y = y;
                SDL_PushEvent(&ev);
            }
            int before = ui_drawn;
            ui_loop(50);
            printf("%d\n", ui_drawn - before);
        } else if (!strcmp(cmd, "selection")) {
            char *text = ui_selection();
            printf("[%s]\n", text ? text : "");
            free(text);
        } else if (!strcmp(cmd, "drag")) {
            float p[4] = {0};
            sscanf(arg, "%f %f %f %f", p, p + 1, p + 2, p + 3);
            for (int i = 0; i < 3; i++) {
                memset(&ev, 0, sizeof ev);
                ev.type = i == 0 ? SDL_EVENT_MOUSE_BUTTON_DOWN : i == 1 ? SDL_EVENT_MOUSE_MOTION : SDL_EVENT_MOUSE_BUTTON_UP;
                if (i == 1) { ev.motion.x = p[2]; ev.motion.y = p[3]; }
                else { ev.button.button = SDL_BUTTON_LEFT; ev.button.x = p[i]; ev.button.y = p[i + 1]; }
                ui_event(&ev);
                ui_frame();
            }
        } else if (!strcmp(cmd, "type")) {
            memset(&ev, 0, sizeof ev);
            ev.type = SDL_EVENT_TEXT_INPUT;
            ev.text.text = arg;
            ui_event(&ev);
        } else if (!strcmp(cmd, "key")) {
            static const struct { const char *name; SDL_Keymod mod; } mods[] = {
                {"ctrl+", SDL_KMOD_LCTRL}, {"shift+", SDL_KMOD_LSHIFT}, {"alt+", SDL_KMOD_LALT}, {"meta+", SDL_KMOD_LGUI}};
            SDL_Keymod mod = 0;
            for (int i = 0; i < 4; i++) if (!strncmp(arg, mods[i].name, strlen(mods[i].name))) { mod |= mods[i].mod; arg += strlen(mods[i].name); }
            SDL_Keycode key = SDL_GetKeyFromName(arg);
            if (!key) u_panic("UNDA_UI_SCRIPT: unknown key %s", arg);
            int size = 0;
            SDL_Keycode c = (SDL_Keycode)u_utf8_decode((const unsigned char *)arg, strlen(arg), &size);
            ui_key(key, arg[size] ? key : c, mod);
        } else if (!strcmp(cmd, "scroll")) {
            char *px = strrchr(arg, ' ');
            if (px) *px++ = 0;
            UiEl *e = ui_select("UNDA_UI_SCRIPT", arg);
            ui_keep(e->key, true)->scroll = fminf(px ? strtof(px, NULL) : 0, ui_max_scroll(e));
        } else if (!strcmp(cmd, "wait")) ui_loop(atof(arg));
        else if (!strcmp(cmd, "jobs")) while (ui->running) ui_loop(1);
        else if (!strcmp(cmd, "dump")) ui_dump(ui->root, 0);
        else if (!strcmp(cmd, "shot")) {
            do ui_draw(); while (ui_pics_waiting() && (SDL_Delay(1), true));
            ui_draw();
            SDL_Surface *s = SDL_RenderReadPixels(ui->ren, NULL);
            if (!s || !SDL_SaveBMP(s, arg)) u_panic("cannot save %s: %s", arg, SDL_GetError());
            SDL_DestroySurface(s);
        } else if (!strcmp(cmd, "bench")) {
            char *sel = strchr(arg, ' ');
            if (sel && atoi(arg) > 0) ui_bench(atoi(arg), sel + 1);
        } else u_panic("UNDA_UI_SCRIPT: unknown command %s", cmd);
        ui_frame();
    }
}

/* the module */

static void ui_want_window(UValue v, const char *fn) {
    if (ui_background) u_panic("%s can't be used in background work", fn);
    if (v.tag != U_PTR || !ui || v.as.p != ui) u_panic("%s first argument must be a window from unui.window", fn);
}

U_BUILTIN_FN(uui_window) {
    (void)env_;
    if (argc != 4) U_ARGC("unui.window", 3);
    UStr *title = u_want_str(argv[0], "unui.window argument 1");
    if (argv[1].tag != U_INT || argv[2].tag != U_INT) u_panic("unui.window size must be INTEGER");
    if (argv[1].as.i < 1 || argv[1].as.i > 16384 || argv[2].as.i < 1 || argv[2].as.i > 16384) u_panic("unui.window size is out of range");
    if (ui) u_panic("unui.window: only one window is supported");
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (argc == 4) {
        if (argv[3].tag != U_MAP) u_panic("unui.window options must be MAP, got %s", u_type_name(argv[3]));
        UMap *m = argv[3].as.m;
        for (size_t i = 0; i < m->len; i++) {
            UValue k = m->entries[i].key, v = m->entries[i].value;
            const char *name = k.tag == U_STR ? k.as.s->data : "";
            bool frame = !strcmp(name, "frame");
            if (!frame && strcmp(name, "resizable")) u_panic("unui.window knows the options frame and resizable, not %s", *name ? name : u_type_name(k));
            if (v.tag != U_BOOL) u_panic("unui.window option %s must be BOOLEAN, got %s", name, u_type_name(v));
            if (!v.as.b && frame) flags |= SDL_WINDOW_BORDERLESS;
            if (!v.as.b && !frame) flags &= ~SDL_WINDOW_RESIZABLE;
        }
    }
    /*
     * draws on the CPU. a GPU driver alone takes more memory than the whole
     * program, and NVIDIA's OpenGL froze a desktop with this module (Xid 13).
     * the environment variables of the same names win over these hints.
     * shortcut: SDL can't show CPU pixels on Wayland, so this goes through
     * Xwayland. write to wl_shm directly when fractional scaling matters
     */
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
    /* what counts as a double click in Chromium, SDL allows 32 pixels in between */
    SDL_SetHint(SDL_HINT_MOUSE_DOUBLE_CLICK_TIME, "500");
    SDL_SetHint(SDL_HINT_MOUSE_DOUBLE_CLICK_RADIUS, "2");
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11,wayland");
    if (!SDL_Init(SDL_INIT_VIDEO)) u_panic("cannot open a window: %s", SDL_GetError());
    if (FT_Init_FreeType(&ui_ft) || !FcInit()) u_panic("cannot load fonts");
    ui = u_xalloc(sizeof *ui);
    ui_sprites = u_xalloc(UI_SPRITES * sizeof *ui_sprites);
    if (!SDL_CreateWindowAndRenderer(title->data, (int)argv[1].as.i, (int)argv[2].as.i, flags, &ui->win, &ui->ren))
        u_panic("cannot open a window: %s%s", SDL_GetError(), !strcmp(SDL_GetCurrentVideoDriver(), "wayland") ? ", on Wayland unui needs Xwayland" : "");
    ui->atlas = ui_texture(UI_ATLAS, UI_ATLAS);
    if (!ui->atlas) u_panic("cannot create a texture: %s", SDL_GetError());
    SDL_SetTextureBlendMode(ui->atlas, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(ui->atlas, SDL_SCALEMODE_NEAREST);
    SDL_SetRenderDrawBlendMode(ui->ren, SDL_BLENDMODE_BLEND);
    ui->cursors[0] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
    ui->cursors[1] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
    ui->cursors[2] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT);
    ui->mx = ui->my = -1;
    ui_atlas_reset();
    ui_load_style();
    u_gc_add_root(&ui_state, sizeof ui_state);
    u_gc_add_root(&ui_held, sizeof ui_held);
    u_gc_add_root(ui_builtin_vals, sizeof ui_builtin_vals);
    u_gc_add_root(&ui->handlers, sizeof ui->handlers);
    return uv_ptr(ui);
}

U_BUILTIN_FN(uui_load_layout) {
    (void)env_;
    U_ARGC("unui.load_layout", 2);
    ui_want_window(argv[0], "unui.load_layout");
    free(ui->layout_path);
    ui->layout_path = ui_resolve(u_want_str(argv[1], "unui.load_layout argument 2")->data);
    ui_load_layout();
    return uv_nil();
}

U_BUILTIN_FN(uui_load_style) {
    (void)env_;
    U_ARGC("unui.load_style", 2);
    ui_want_window(argv[0], "unui.load_style");
    free(ui->style_path);
    ui->style_path = ui_resolve(u_want_str(argv[1], "unui.load_style argument 2")->data);
    ui_load_style();
    return uv_nil();
}

/* the row is only looked up after the next layout, a handler that calls this
 * usually changes the rows too */
U_BUILTIN_FN(uui_scroll_to) {
    (void)env_;
    U_ARGC("unui.scroll_to", 3);
    ui_want_window(argv[0], "unui.scroll_to");
    UStr *selector = u_want_str(argv[1], "unui.scroll_to argument 2");
    if (argv[2].tag != U_INT) u_panic("unui.scroll_to argument 3 must be INTEGER, got %s", u_type_name(argv[2]));
    free(ui->show);
    ui->show = strdup(selector->data);
    ui->show_row = argv[2].as.i;
    ui->show_file = u_file;
    ui->show_line = u_line;
    ui->show_col = u_col;
    ui->dirty = true;
    return uv_nil();
}

/* shortcut: one thread per call, each with its own copies. use a pool when apps start hundreds at once */
U_BUILTIN_FN(uui_start) {
    (void)env_;
    U_ARGC("unui.start", 4);
    ui_want_window(argv[0], "unui.start");
    if (argv[1].tag != U_FN && argv[1].tag != U_BUILTIN) u_panic("unui.start argument 2 must be a function, got %s", u_type_name(argv[1]));
    if (argv[1].tag == U_FN && argv[1].as.fn->arity != 1) u_panic("unui.start runs a function with 1 parameter, this one has %d", argv[1].as.fn->arity);
    const char *handler = u_want_str(argv[3], "unui.start argument 4")->data;
    if (ui->handlers.tag == U_MAP) ui_handler(handler);
    UiJob *job = u_xalloc(sizeof *job);
    *job = (UiJob){.roots = u_gc_roots, .fn = argv[1], .value = argv[2], .handler = strdup(handler), .file = u_file, .line = u_line, .col = u_col};
    sem_init(&job->started, 0, 0);
    sem_init(&job->taken, 0, 0);
    pthread_t th;
    if (!u_thread_start(&th, ui_job_thread, job)) u_panic("unui.start: cannot start a thread");
    pthread_detach(th);
    ui_wait(&job->started);
    ui->running++;
    return uv_nil();
}

U_BUILTIN_FN(uui_run) {
    (void)env_;
    U_ARGC("unui.run", 3);
    ui_want_window(argv[0], "unui.run");
    if (argv[1].tag != U_STRUCT && argv[1].tag != U_MAP) u_panic("unui.run state must be a struct or a map, got %s", u_type_name(argv[1]));
    if (argv[2].tag != U_MAP) u_panic("unui.run handlers must be MAP, got %s", u_type_name(argv[2]));
    if (!ui->layout_path) u_panic("unui.run needs a layout, call unui.load_layout first");
    ui_state = argv[1];
    ui->handlers = argv[2];
    char *script = getenv("UNDA_UI_SCRIPT");
    ui_frame();
    if (script) {
        script = strdup(script);
        ui_script(script);
        free(script);
        return ui_state;
    }
    SDL_SetRenderVSync(ui->ren, 1);
    ui_loop(-1);
    pthread_mutex_lock(&ui_lock);
    ui_closed = true; /* from here on nobody wants a result */
    pthread_mutex_unlock(&ui_lock);
    SDL_DestroyWindow(ui->win);
    SDL_Quit();
    return ui_state;
}

static const UBuiltinDef u_ui_defs[] = {
    {"window", uui_window, "unui.window"}, {"load_layout", uui_load_layout, "unui.load_layout"},
    {"load_style", uui_load_style, "unui.load_style"}, {"run", uui_run, "unui.run"}, {"start", uui_start, "unui.start"},
    {"scroll_to", uui_scroll_to, "unui.scroll_to"}, {NULL, NULL, NULL}};
