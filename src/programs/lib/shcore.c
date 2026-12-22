// The shell language (sh.h): reading commands, expanding words and running
// them. Nothing here knows which system it runs on; that is shos.h.
//
// A command is parsed into a tree of nodes in an arena that is let go once
// the command has run. Words stay as the text they were typed as, and are
// expanded only when their command runs. A function keeps its body as text
// and parses it again at each call.
//
// Expansion builds a word a character at a time, each with a mark that says
// where it came from (typed, quoted, or the result of an expansion): field
// splitting looks only at the results of expansions, and wildcards only at
// what was not quoted.
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include "sh.h"
#include "shos.h"
#include "pfcore.h"

// The C library: Ringtail's (lib.h) or the host's.
void* memcpy(void* dst, const void* src, size_t n);
void* memmove(void* dst, const void* src, size_t n);
void* memset(void* dst, int c, size_t n);
int memcmp(const void* a, const void* b, size_t n);
size_t strlen(const char* s);
int strcmp(const char* a, const char* b);
int strncmp(const char* a, const char* b, size_t n);
char* strchr(const char* s, int c);
void* malloc(size_t n);
void* realloc(void* p, size_t n);
void free(void* p);
int vsnprintf(char* buf, size_t size, const char* fmt, va_list ap);
int snprintf(char* buf, size_t size, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

// errno and signal numbers: Ringtail's are Linux's.
#define E_NOENT  2
#define E_INTR   4
#define E_NOEXEC 8
#define E_INVAL  22
#define SIG_INT  2

#define MAX_DEPTH  200   // how deeply commands may nest in the text
#define MAX_CALLS  100   // how deeply functions may call each other
#define HEREDOC_MAX 4096 // a here-document goes through a pipe this big
#define MAX_BG     32    // background jobs `wait` remembers

volatile int sh_interrupted;

// ---- Memory ----

static __attribute__((noreturn)) void oom(void) {
    static const char m[] = "sh: out of memory\n";
    shos_write(2, m, sizeof m - 1);
    shos_exit(2);
}

static void* xmalloc(size_t n) {
    void* p = malloc(n ? n : 1);
    if (!p) oom();
    return p;
}

static void* xrealloc(void* p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) oom();
    return p;
}

static char* xstrndup(const char* s, size_t n) {
    char* d = xmalloc(n + 1);
    memcpy(d, s, n);
    d[n] = 0;
    return d;
}

static char* xstrdup(const char* s) { return xstrndup(s, strlen(s)); }

// The arena: what one command needs while it is parsed and run.
typedef struct ablock {
    struct ablock* prev;
    size_t used, size, pad;  // (pad: data starts 16-aligned)
    char data[];
} ablock_t;
static ablock_t* arena;
typedef struct { ablock_t* b; size_t used; } amark_t;

static void* aalloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!arena || arena->used + n > arena->size) {
        size_t size = 8192 - sizeof(ablock_t);
        if (n > size) size = n;
        ablock_t* b = xmalloc(sizeof *b + size);
        b->prev = arena;
        b->used = 0;
        b->size = size;
        arena = b;
    }
    void* p = arena->data + arena->used;
    arena->used += n;
    memset(p, 0, n);
    return p;
}

static amark_t amark(void) {
    amark_t m = { arena, arena ? arena->used : 0 };
    return m;
}

static void arelease(amark_t m) {
    while (arena != m.b) {
        ablock_t* p = arena->prev;
        free(arena);
        arena = p;
    }
    if (arena) arena->used = m.used;
}

static char* adup(const char* s, int n) {
    char* d = aalloc((size_t)n + 1);
    memcpy(d, s, (size_t)n);
    return d;
}

// Text that grows (malloc'd).
typedef struct { char* s; int n, cap; } str_t;

static void sput(str_t* b, const char* s, int n) {
    if (b->n + n + 1 > b->cap) {
        b->cap = (b->n + n + 1) * 2 + 32;
        b->s = xrealloc(b->s, (size_t)b->cap);
    }
    memcpy(b->s + b->n, s, (size_t)n);
    b->n += n;
    b->s[b->n] = 0;
}

static void sputc(str_t* b, char c) { sput(b, &c, 1); }
static void sputs(str_t* b, const char* s) { sput(b, s, (int)strlen(s)); }

// A list of strings, NULL-terminated (the array is malloc'd).
typedef struct { char** v; int n, cap; } argv_t;

static void av_add(argv_t* a, char* s) {
    if (a->n + 2 > a->cap) {
        a->cap = a->cap * 2 + 8;
        a->v = xrealloc(a->v, (size_t)a->cap * sizeof *a->v);
    }
    a->v[a->n++] = s;
    a->v[a->n] = 0;
}

// ---- Small helpers ----

static int is_digit(int c) { return c >= '0' && c <= '9'; }
static int is_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int is_name1(int c) { return is_alpha(c) || c == '_'; }
static int is_namec(int c) { return is_name1(c) || is_digit(c); }

// Whether s[0..n) is a variable name.
static int is_name(const char* s, int n) {
    if (n <= 0 || !is_name1((unsigned char)s[0])) return 0;
    for (int i = 1; i < n; i++)
        if (!is_namec((unsigned char)s[i])) return 0;
    return 1;
}

static char* itoa64(int64_t v, char* buf) {  // buf: 24 bytes
    char t[24];
    int n = 0;
    uint64_t u = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    do t[n++] = (char)('0' + u % 10); while (u /= 10);
    int k = 0;
    if (v < 0) buf[k++] = '-';
    while (n) buf[k++] = t[--n];
    buf[k] = 0;
    return buf;
}

// A decimal number, all of s; 0 on success.
static int parse_int(const char* s, int64_t* out) {
    int neg = 0;
    uint64_t v = 0;
    if (*s == '-' || *s == '+') neg = *s++ == '-';
    if (!*s) return -1;
    for (; *s; s++) {
        if (!is_digit((unsigned char)*s)) return -1;
        if (v > (UINT64_C(1) << 63) / 10) return -1;
        v = v * 10 + (uint64_t)(*s - '0');
        if (v > (UINT64_C(1) << 63)) return -1;
    }
    if (!neg && v == (UINT64_C(1) << 63)) return -1;
    *out = neg ? (int64_t)(0 - v) : (int64_t)v;
    return 0;
}

// ---- The shell's state ----

enum { CTL_NONE, CTL_BREAK, CTL_CONTINUE, CTL_RETURN, CTL_EXIT, CTL_ABORT, CTL_INTR };

typedef struct var {
    struct var* next;
    char* name, *val;  // val 0: not set yet, but exported or read-only (export x)
    int exported, ro;
} var_t;

typedef struct func {
    struct func* next;
    char* name, *body;
    int len;
} func_t;

// A variable's value before a function changed it (local), or before a
// command's own assignments (x=1 cmd), to be put back.
typedef struct save {
    struct save* next;
    char* name, *val;  // val 0: it was unset
    int exported, ro, had;  // had: the variable was there (unset but exported or read-only)
} save_t;

static struct {
    const sh_front_t* front;
    int interactive;  // the prompt's own shell
    int ui;           // messages as at the prompt (also in its child shells)
    char* arg0;
    char** pv;        // the positional parameters (malloc'd)
    int pc;
    int last;         // $?
    int ctl, ctln;    // control flow under way, and break/continue's count
    int exit_status, abort_status, retval;
    int opt_e, opt_u, opt_x, opt_f;
    int noerrexit;    // > 0 where set -e does not apply
    int loops, fdepth, dotdepth;
    int pid, bg;      // $$ and $!
    int bgids[MAX_BG], nbg;
    int subst_status, did_subst;
    str_t* cap;       // where a builtin's output goes inside $( )
    save_t** frame;   // the running function's saved variables
    int slots;        // the descriptor slots in use for saving
    int sig_reported;
    int wfail;  // a builtin could not write its output
    int exit_asked;
    int feed_skip;
} S;

#define NBUCKETS 64
static var_t* vars[NBUCKETS];
static func_t* funcs;

static unsigned vhash(const char* s, int n) {
    unsigned h = 5381;
    for (int i = 0; i < n; i++) h = h * 33 + (unsigned char)s[i];
    return h % NBUCKETS;
}

static var_t* vfind(const char* name, int n) {
    for (var_t* v = vars[vhash(name, n)]; v; v = v->next)
        if ((int)strlen(v->name) == n && memcmp(v->name, name, (size_t)n) == 0) return v;
    return 0;
}

static const char* vget(const char* name) {
    var_t* v = vfind(name, (int)strlen(name));
    return v ? v->val : 0;
}

static int gopt_pos;  // getopts: where it is in a bundle like -ab (0: at the start)

// The variable, made (unset, not exported) if it is not there.
static var_t* vmake(const char* name, int n) {
    var_t* v = vfind(name, n);
    if (v) return v;
    v = xmalloc(sizeof *v);
    v->name = xstrndup(name, (size_t)n);
    v->val = 0;
    v->exported = v->ro = 0;
    unsigned h = vhash(name, n);
    v->next = vars[h];
    vars[h] = v;
    return v;
}

static void vput(const char* name, int n, const char* val) {  // read-only or not
    if (n == 6 && !memcmp(name, "OPTIND", 6)) gopt_pos = 0;
    var_t* v = vmake(name, n);
    char* copy = xstrdup(val);
    free(v->val);
    v->val = copy;
}

static void say(const char* fmt, ...);

static void ro_error(const char* name, int n) {
    say("%.*s: readonly variable", n > 60 ? 60 : n, name);
}

// Sets a variable. -1 (and a message) if it is read-only.
static int vsetn(const char* name, int n, const char* val) {
    var_t* v = vfind(name, n);
    if (v && v->ro) {
        ro_error(name, n);
        return -1;
    }
    vput(name, n, val);
    return 0;
}

static int vset(const char* name, const char* val) { return vsetn(name, (int)strlen(name), val); }

static int is_ro(const char* name, int n) {
    var_t* v = vfind(name, n);
    return v && v->ro;
}

static void vdrop(const char* name) {  // read-only or not
    int n = (int)strlen(name);
    if (!strcmp(name, "OPTIND")) gopt_pos = 0;
    for (var_t** p = &vars[vhash(name, n)]; *p; p = &(*p)->next) {
        if (strcmp((*p)->name, name) == 0) {
            var_t* v = *p;
            *p = v->next;
            free(v->name);
            free(v->val);
            free(v);
            return;
        }
    }
}

// Unsets a variable. -1 if it is read-only.
static int vunset(const char* name) {
    if (is_ro(name, (int)strlen(name))) return -1;
    vdrop(name);
    return 0;
}

// ---- Aliases ----

typedef struct alias {
    struct alias* next;
    char* name, *val;
} alias_t;

static alias_t* aliases;  // sorted by name

static alias_t* alias_find(const char* name, int n) {
    for (alias_t* a = aliases; a; a = a->next)
        if ((int)strlen(a->name) == n && memcmp(a->name, name, (size_t)n) == 0) return a;
    return 0;
}

// What an alias can be called: no blanks, quotes, $, `, / or = and
// nothing that ends a word.
static int is_alias_name(const char* s, int n) {
    for (int i = 0; i < n; i++)
        if (strchr(" \t\n;&|<>()=/$`\\'\"", s[i])) return 0;
    return n > 0;
}

static void alias_set(const char* name, int n, const char* val) {
    alias_t* a = alias_find(name, n);
    if (!a) {
        a = xmalloc(sizeof *a);
        a->name = xstrndup(name, (size_t)n);
        a->val = 0;
        alias_t** p = &aliases;
        while (*p && strcmp((*p)->name, a->name) < 0) p = &(*p)->next;
        a->next = *p;
        *p = a;
    }
    free(a->val);
    a->val = xstrdup(val);
}

static int alias_drop(const char* name) {
    for (alias_t** p = &aliases; *p; p = &(*p)->next) {
        if (strcmp((*p)->name, name) == 0) {
            alias_t* a = *p;
            *p = a->next;
            free(a->name);
            free(a->val);
            free(a);
            return 0;
        }
    }
    return -1;
}

static func_t* ffind(const char* name) {
    for (func_t* f = funcs; f; f = f->next)
        if (strcmp(f->name, name) == 0) return f;
    return 0;
}

static void fdefine(const char* name, int n, char* body, int len) {
    func_t* f;
    for (f = funcs; f; f = f->next)
        if ((int)strlen(f->name) == n && memcmp(f->name, name, (size_t)n) == 0) break;
    if (!f) {
        f = xmalloc(sizeof *f);
        f->name = xstrndup(name, (size_t)n);
        f->next = funcs;
        funcs = f;
    } else {
        free(f->body);
    }
    f->body = body;
    f->len = len;
}

static void fremove(const char* name) {
    for (func_t** p = &funcs; *p; p = &(*p)->next) {
        if (strcmp((*p)->name, name) == 0) {
            func_t* f = *p;
            *p = f->next;
            free(f->name);
            free(f->body);
            free(f);
            return;
        }
    }
}

// Remembers name's value in *list, unless it is there already.
static void save_var(save_t** list, const char* name, int n) {
    for (save_t* s = *list; s; s = s->next)
        if ((int)strlen(s->name) == n && memcmp(s->name, name, (size_t)n) == 0) return;
    save_t* s = xmalloc(sizeof *s);
    s->name = xstrndup(name, (size_t)n);
    var_t* v = vfind(name, n);
    s->val = v && v->val ? xstrdup(v->val) : 0;
    s->exported = v && v->exported;
    s->ro = v && v->ro;
    s->had = v != 0;
    s->next = *list;
    *list = s;
}

// Puts back what list saved, newest first.
static void restore_vars(save_t* list) {
    while (list) {
        save_t* s = list;
        list = s->next;
        if (s->had) {
            int n = (int)strlen(s->name);
            var_t* v = vmake(s->name, n);
            free(v->val);
            v->val = s->val ? xstrdup(s->val) : 0;
            v->exported = s->exported;
            v->ro = s->ro;
            if (n == 6 && !memcmp(s->name, "OPTIND", 6)) gopt_pos = 0;
        } else {
            vdrop(s->name);
        }
        free(s->name);
        free(s->val);
        free(s);
    }
}

static void set_params(char** v, int n) {
    for (int i = 0; i < S.pc; i++) free(S.pv[i]);
    free(S.pv);
    S.pv = xmalloc((size_t)(n + 1) * sizeof *S.pv);
    for (int i = 0; i < n; i++) S.pv[i] = xstrdup(v[i]);
    S.pv[n] = 0;
    S.pc = n;
}

static const char* ifs(void) {
    const char* v = vget("IFS");
    return v ? v : " \t\n";
}

// ---- Messages ----

// Where messages go when not to the shell's own standard error: a
// command's 2> while the shell speaks for it (it could not be started).
static int say_fd = 2;

static void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char* fmt, ...) {
    char buf[600];
    int k = 0;
    if (!S.ui) {
        k = snprintf(buf, sizeof buf, "%s: ", S.arg0 ? S.arg0 : "sh");
        if (k < 0 || k > 200) k = 0;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + k, sizeof buf - (size_t)k - 1, fmt, ap);
    va_end(ap);
    size_t n = strlen(buf);
    buf[n++] = '\n';
    buf[n] = 0;
    if (say_fd != 2) shos_write(say_fd, buf, n);
    else if (S.front && S.front->message) S.front->message(buf);
    else shos_write(2, buf, n);
}

// An error that stops the command (and a script).
static void sh_abort(int status) {
    if (!S.ctl) {
        S.ctl = CTL_ABORT;
        S.abort_status = status;
    }
}

// ---- Reading commands: tokens ----

enum {
    T_EOF, T_NL, T_WORD, T_IONUM, T_SEMI, T_AMP, T_PIPE, T_AND, T_OR, T_DSEMI, T_LPAR, T_RPAR,
    T_LESS, T_GREAT, T_DGREAT, T_LESSAND, T_GREATAND, T_LESSGREAT, T_DLESS, T_DLESSDASH, T_CLOBBER,
};
enum { P_OK, P_MORE, P_BAD };

// Where a here-document's text is in the source, and where its << is.
typedef struct hdrec {
    struct hdrec* next;
    int op_at, bs, be;  // be: past the line with the delimiter
} hdrec_t;

// Text that aliases were put into: the source with an alias's value in
// place of its name.
typedef struct srcbuf {
    struct srcbuf* next;
    char text[];
} srcbuf_t;

typedef struct {
    const char* base;
    int len;
    hdrec_t* hdocs, **hdtail;
    srcbuf_t* own;       // the texts aliases made, newest (base) first
    int tail_at, tail_orig;  // from base[tail_at] on, the text is the original from tail_orig
} src_t;

typedef struct word {
    struct word* next;
    const char* p;
    int n;
} word_t;

typedef struct redir {
    struct redir* next;
    int fd, op, op_at;
    const char* p;       // the word, as written
    int n;
    const char* dp;      // a here-document's delimiter, quotes removed
    int dn;
    const char* body;    // its text
    int blen, quoted, strip;
} redir_t;

enum { N_LIST, N_AND, N_OR, N_PIPE, N_SIMPLE, N_IF, N_WHILE, N_UNTIL, N_FOR, N_CASE, N_BRACE, N_SUBSHELL, N_FUNC };

typedef struct citem {
    struct citem* next;
    word_t* pats;
    struct node* body;  // 0: nothing to run
} citem_t;

typedef struct node {
    int kind, s, e;      // s..e: its text in src
    src_t* src;
    struct node* next;   // in a list or pipeline
    int bg;              // in a list: ended by &
    redir_t* redirs;
    word_t* assigns, *words;  // N_SIMPLE; N_FOR's list; N_CASE's subject
    struct node* kids;   // N_LIST, N_PIPE
    int bang;
    struct node* a, *b, *c;  // if: condition, then, else; loops: condition, body; and/or: both sides
    const char* name;    // N_FOR, N_FUNC
    int nlen, has_in;
    citem_t* items;
} node_t;

typedef struct {
    src_t* src;
    const char* s;
    int n, i;
    int eof_ok;          // the end of the text ends a command
    int have, tok, ts, te;
    int pe;              // the end of the last token taken
    int err;
    char emsg[160];
    redir_t* pend[16];   // here-documents waiting for their line to end
    int npend;
    int depth;
    int noalias;         // the text was read once already (a function's body)
    int incs;            // inside $( ) while finding its end
    int anext;           // 1 + where an alias's value ended in a blank: the next word may be one too
    struct { alias_t* a; int end; } astk[16];  // the aliases whose text is being read
    int nastk;
} lex_t;

static void lx_init(lex_t* L, src_t* src, int eof_ok) {
    memset(L, 0, sizeof *L);
    L->src = src;
    L->s = src->base;
    L->n = src->len;
    L->eof_ok = eof_ok;
}

static void lx_bad(lex_t* L, const char* msg) {
    if (L->err) return;
    L->err = P_BAD;
    snprintf(L->emsg, sizeof L->emsg, "%s", msg);
}

// The text ended in the middle of something.
static void lx_eof(lex_t* L) {
    if (L->err) return;
    if (!L->eof_ok) L->err = P_MORE;
    else lx_bad(L, "syntax error: unexpected end of file");
}

static void scan_dollar(lex_t* L, int dq);
static node_t* p_clist(lex_t* L, int empty_ok);
static int tok(lex_t* L);

static void scan_bq(lex_t* L) {  // at the opening backquote
    const char* s = L->s;
    int i = L->i + 1;
    for (;;) {
        if (i >= L->n) { L->i = L->n; lx_eof(L); return; }
        if (s[i] == '\\') { i += 2; continue; }
        if (s[i] == '`') { L->i = i + 1; return; }
        i++;
    }
}

static void scan_dq(lex_t* L) {  // after the opening quote
    const char* s = L->s;
    while (!L->err) {
        if (L->i >= L->n) { lx_eof(L); return; }
        char c = s[L->i];
        if (c == '"') { L->i++; return; }
        if (c == '\\') {
            if (L->i + 1 >= L->n) { L->i = L->n; lx_eof(L); return; }
            L->i += 2;
        } else if (c == '`') {
            scan_bq(L);
        } else if (c == '$') {
            scan_dollar(L, 1);
        } else {
            L->i++;
        }
    }
}

static void scan_arith(lex_t* L) {  // at $((
    const char* s = L->s;
    int i = L->i + 3, depth = 0;
    for (;;) {
        if (i >= L->n) { L->i = L->n; lx_eof(L); return; }
        char c = s[i];
        if (c == '\\') { i += 2; continue; }
        if (c == '(') depth++;
        if (c == ')') {
            if (depth == 0) {
                if (i + 1 >= L->n) { L->i = L->n; lx_eof(L); return; }
                if (s[i + 1] != ')') { lx_bad(L, "syntax error: unbalanced ( ) in $(( ))"); return; }
                L->i = i + 2;
                return;
            }
            depth--;
        }
        i++;
    }
}

// $( ): the commands inside are parsed to find its end.
static void scan_cmdsub(lex_t* L) {
    if (L->depth >= MAX_DEPTH) { lx_bad(L, "commands nested too deeply"); return; }
    lex_t save = *L;
    L->i += 2;
    L->have = 0;
    L->npend = 0;
    L->depth++;
    L->incs++;  // aliases inside are put in when it runs
    p_clist(L, 1);
    int end = L->n;
    if (!L->err) {
        if (tok(L) == T_RPAR) end = L->te;
        else if (tok(L) == T_EOF) lx_eof(L);
        else lx_bad(L, "syntax error: no ) for $(");
    }
    int err = L->err;
    char msg[sizeof L->emsg];
    memcpy(msg, L->emsg, sizeof msg);
    *L = save;
    L->i = end;
    if (err) {
        L->err = err;
        memcpy(L->emsg, msg, sizeof msg);
    }
}

static void scan_brace(lex_t* L, int dq) {  // at ${
    const char* s = L->s;
    L->i += 2;
    while (!L->err) {
        if (L->i >= L->n) { lx_eof(L); return; }
        char c = s[L->i];
        if (c == '}') { L->i++; return; }
        if (c == '\\') {
            if (L->i + 1 >= L->n) { L->i = L->n; lx_eof(L); return; }
            L->i += 2;
        } else if (c == '\'' && !dq) {
            int j = L->i + 1;
            while (j < L->n && s[j] != '\'') j++;
            if (j >= L->n) { L->i = L->n; lx_eof(L); return; }
            L->i = j + 1;
        } else if (c == '"') {
            L->i++;
            scan_dq(L);
        } else if (c == '`') {
            scan_bq(L);
        } else if (c == '$') {
            scan_dollar(L, dq);
        } else {
            L->i++;
        }
    }
}

static void scan_dollar(lex_t* L, int dq) {  // at $
    const char* s = L->s;
    if (L->i + 1 < L->n && s[L->i + 1] == '(') {
        if (L->i + 2 < L->n && s[L->i + 2] == '(') scan_arith(L);
        else scan_cmdsub(L);
    } else if (L->i + 1 < L->n && s[L->i + 1] == '{') {
        scan_brace(L, dq);
    } else {
        L->i++;
    }
}

static int is_meta(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '&' || c == '|' || c == '<' || c == '>' || c == '(' || c == ')';
}

static void scan_word(lex_t* L) {
    const char* s = L->s;
    while (L->i < L->n && !L->err) {
        char c = s[L->i];
        if (is_meta(c)) break;
        if (c == '\\') {
            if (L->i + 2 == L->n && s[L->i + 1] == '\n' && !L->eof_ok) {  // the line goes on
                L->i = L->n;
                lx_eof(L);
            } else if (L->i + 1 < L->n) L->i += 2;
            else if (L->eof_ok) L->i++;
            else lx_eof(L);
        } else if (c == '\'') {
            int j = L->i + 1;
            while (j < L->n && s[j] != '\'') j++;
            if (j >= L->n) { L->i = L->n; lx_eof(L); return; }
            L->i = j + 1;
        } else if (c == '"') {
            L->i++;
            scan_dq(L);
        } else if (c == '`') {
            scan_bq(L);
        } else if (c == '$') {
            scan_dollar(L, 0);
        } else {
            L->i++;
        }
    }
}

// The here-documents whose line just ended.
static void lx_heredocs(lex_t* L) {
    const char* s = L->s;
    for (int k = 0; k < L->npend; k++) {
        redir_t* r = L->pend[k];
        int bs = L->i, i = L->i;
        for (;;) {
            int le = i;
            while (le < L->n && s[le] != '\n') le++;
            if (le >= L->n && !L->eof_ok) { L->err = P_MORE; return; }
            int ls = i;
            if (r->strip)
                while (ls < le && s[ls] == '\t') ls++;
            if (le - ls == r->dn && memcmp(s + ls, r->dp, (size_t)r->dn) == 0) {
                r->body = s + bs;
                r->blen = i - bs;
                i = le < L->n ? le + 1 : L->n;
                break;
            }
            if (le >= L->n) {  // the end of the text ends it too
                r->body = s + bs;
                r->blen = L->n - bs;
                i = L->n;
                break;
            }
            i = le + 1;
        }
        hdrec_t* h = aalloc(sizeof *h);
        h->op_at = r->op_at;
        h->bs = bs;
        h->be = i;
        *L->src->hdtail = h;
        L->src->hdtail = &h->next;
        L->i = i;
    }
    L->npend = 0;
}

static void lx_scan(lex_t* L) {
    const char* s = L->s;
    int n = L->n;
    if (L->err) {
        L->tok = T_EOF;
        L->ts = L->te = L->i;
        return;
    }
    for (;;) {
        while (L->i < n && (s[L->i] == ' ' || s[L->i] == '\t')) L->i++;
        if (L->i + 1 < n && s[L->i] == '\\' && s[L->i + 1] == '\n') {
            L->i += 2;
            if (L->i >= n && !L->eof_ok) {
                L->err = P_MORE;
                L->tok = T_EOF;
                L->ts = L->te = L->i;
                return;
            }
            continue;
        }
        if (L->i < n && s[L->i] == '#') {
            while (L->i < n && s[L->i] != '\n') L->i++;
            continue;
        }
        break;
    }
    L->ts = L->i;
    if (L->i >= n) {
        if (L->npend) {
            if (!L->eof_ok) L->err = P_MORE;
            for (int k = 0; k < L->npend; k++) {
                L->pend[k]->body = s + n;
                L->pend[k]->blen = 0;
            }
            L->npend = 0;
        }
        L->tok = T_EOF;
        L->te = L->i;
        return;
    }
    char c = s[L->i];
    char d = L->i + 1 < n ? s[L->i + 1] : 0;
    char e = L->i + 2 < n ? s[L->i + 2] : 0;
    int t = -1, len = 1;
    switch (c) {
    case '\n': t = T_NL; break;
    case ';': if (d == ';') t = T_DSEMI, len = 2; else t = T_SEMI; break;
    case '&': if (d == '&') t = T_AND, len = 2; else t = T_AMP; break;
    case '|': if (d == '|') t = T_OR, len = 2; else t = T_PIPE; break;
    case '(': t = T_LPAR; break;
    case ')': t = T_RPAR; break;
    case '<':
        if (d == '<' && e == '-') t = T_DLESSDASH, len = 3;
        else if (d == '<') t = T_DLESS, len = 2;
        else if (d == '&') t = T_LESSAND, len = 2;
        else if (d == '>') t = T_LESSGREAT, len = 2;
        else t = T_LESS;
        break;
    case '>':
        if (d == '>') t = T_DGREAT, len = 2;
        else if (d == '&') t = T_GREATAND, len = 2;
        else if (d == '|') t = T_CLOBBER, len = 2;
        else t = T_GREAT;
        break;
    }
    if (t >= 0) {
        L->i += len;
        L->tok = t;
        L->te = L->i;
        if (t == T_NL && L->npend) lx_heredocs(L);
        return;
    }
    scan_word(L);
    L->te = L->i;
    L->tok = T_WORD;
    int digits = 1;
    for (int k = L->ts; k < L->te; k++) digits &= is_digit((unsigned char)s[k]);
    if (digits && L->i < n && (s[L->i] == '<' || s[L->i] == '>')) L->tok = T_IONUM;
    if (L->err) L->tok = T_EOF;
}

static int tok(lex_t* L) {
    if (!L->have) {
        lx_scan(L);
        L->have = 1;
    }
    return L->tok;
}

static void adv(lex_t* L) {
    tok(L);
    if (L->tok != T_NL && L->tok != T_EOF) L->pe = L->te;
    L->have = 0;
}

// ---- Reading commands: the grammar ----

static node_t* nnew(lex_t* L, int kind, int s) {
    node_t* x = aalloc(sizeof *x);
    x->kind = kind;
    x->s = x->e = s;
    x->src = L->src;
    return x;
}

static int is_word(lex_t* L, const char* w) {
    return tok(L) == T_WORD && L->te - L->ts == (int)strlen(w) && memcmp(L->s + L->ts, w, (size_t)(L->te - L->ts)) == 0;
}

static int is_term(lex_t* L) {
    int t = tok(L);
    if (t == T_RPAR || t == T_DSEMI || t == T_EOF) return 1;
    static const char* const words[] = { "then", "else", "elif", "fi", "do", "done", "esac", "}" };
    for (size_t i = 0; i < sizeof words / sizeof *words; i++)
        if (is_word(L, words[i])) return 1;
    return 0;
}

// A syntax error at the token in hand.
static void near(lex_t* L) {
    if (L->err) return;
    if (tok(L) == T_EOF) { lx_eof(L); return; }
    char t[48];
    if (L->tok == T_NL) {
        snprintf(t, sizeof t, "newline");
    } else {
        int n = L->te - L->ts;
        if (n > 40) n = 40;
        memcpy(t, L->s + L->ts, (size_t)n);
        t[n] = 0;
    }
    char m[100];
    snprintf(m, sizeof m, "syntax error near unexpected token '%s'", t);
    lx_bad(L, m);
}

static void skip_nl(lex_t* L) {
    while (tok(L) == T_NL) adv(L);
}

static int expect(lex_t* L, const char* w) {
    if (is_word(L, w)) {
        adv(L);
        return 1;
    }
    near(L);
    return 0;
}

static int is_redir(int t) { return t == T_IONUM || (t >= T_LESS && t <= T_CLOBBER); }

static int is_reserved(lex_t* L) {
    static const char* const words[] = { "!", "{", "}", "case", "do", "done", "elif", "else", "esac", "fi", "for", "if", "in", "then", "until", "while" };
    for (size_t i = 0; i < sizeof words / sizeof *words; i++)
        if (is_word(L, words[i])) return 1;
    return 0;
}

// Puts v in place of the word in hand, in a copy of the text, and reads
// on from its start. The texts before stay, for the words taken from them.
static void lx_splice(lex_t* L, const char* v, int vn) {
    src_t* src = L->src;
    int ts = L->ts, te = L->te, d = vn - (te - ts);
    srcbuf_t* b = xmalloc(sizeof *b + (size_t)(L->n + d) + 1);
    memcpy(b->text, L->s, (size_t)ts);
    memcpy(b->text + ts, v, (size_t)vn);
    memcpy(b->text + ts + vn, L->s + te, (size_t)(L->n - te));
    b->text[L->n + d] = 0;
    b->next = src->own;
    src->own = b;
    if (te > src->tail_at) {
        src->tail_orig += te - src->tail_at;
        src->tail_at = ts + vn;
    } else {
        src->tail_at += d;
    }
    src->base = b->text;
    src->len += d;
    L->s = src->base;
    L->n = src->len;
    L->i = ts;
    L->have = 0;
    for (int k = 0; k < L->nastk; k++)
        if (L->astk[k].end >= te) L->astk[k].end += d;
    if (L->anext && L->anext - 1 >= te) L->anext += d;
}

// If the word in hand is an alias, puts its value there. 1 if it did.
static int alias_try(lex_t* L) {
    if (L->noalias || L->incs || !aliases || tok(L) != T_WORD || is_reserved(L)) return 0;
    alias_t* a = alias_find(L->s + L->ts, L->te - L->ts);
    if (!a) return 0;
    while (L->nastk && L->astk[L->nastk - 1].end <= L->ts) L->nastk--;
    for (int k = 0; k < L->nastk; k++)
        if (L->astk[k].a == a) return 0;  // it is in its own value
    if (L->nastk == (int)(sizeof L->astk / sizeof *L->astk)) return 0;
    int ts = L->ts, vn = (int)strlen(a->val);
    lx_splice(L, a->val, vn);
    L->astk[L->nastk].a = a;
    L->astk[L->nastk++].end = ts + vn;
    if (vn && (a->val[vn - 1] == ' ' || a->val[vn - 1] == '\t')) L->anext = ts + vn + 1;
    return 1;
}

// Back to the caller's own text once what aliases made has been read,
// so that their copies end with the command that used them.
static void src_release(src_t* src) {
    while (src->own) {
        srcbuf_t* b = src->own;
        src->own = b->next;
        free(b);
    }
}

static word_t* wnew(lex_t* L) {
    word_t* w = aalloc(sizeof *w);
    w->p = L->s + L->ts;
    w->n = L->te - L->ts;
    return w;
}

// A here-document's delimiter, with its quotes taken off.
static void hd_delim(redir_t* r) {
    char* d = aalloc((size_t)r->n + 1);
    int k = 0;
    for (int i = 0; i < r->n; i++) {
        char c = r->p[i];
        if (c == '\\' && i + 1 < r->n) {
            d[k++] = r->p[++i];
            r->quoted = 1;
        } else if (c == '\'') {
            r->quoted = 1;
            while (++i < r->n && r->p[i] != '\'') d[k++] = r->p[i];
        } else if (c == '"') {
            r->quoted = 1;
            while (++i < r->n && r->p[i] != '"') {
                if (r->p[i] == '\\' && i + 1 < r->n && strchr("$`\"\\", r->p[i + 1])) i++;
                d[k++] = r->p[i];
            }
        } else {
            d[k++] = c;
        }
    }
    r->dp = d;
    r->dn = k;
}

static int p_redirect(lex_t* L, redir_t*** tail) {
    int fd = -1, op_at = (tok(L), L->ts);
    if (L->tok == T_IONUM) {
        if (L->te - L->ts > 1) { lx_bad(L, "only descriptors 0 to 9 can be redirected"); return 0; }
        fd = L->s[L->ts] - '0';
        adv(L);
    }
    int op = tok(L);
    adv(L);
    if (tok(L) != T_WORD) { near(L); return 0; }
    redir_t* r = aalloc(sizeof *r);
    r->op = op;
    r->op_at = op_at;
    r->fd = fd >= 0 ? fd : (op == T_LESS || op == T_LESSAND || op == T_LESSGREAT || op == T_DLESS || op == T_DLESSDASH) ? 0 : 1;
    r->p = L->s + L->ts;
    r->n = L->te - L->ts;
    adv(L);
    if (op == T_DLESS || op == T_DLESSDASH) {
        r->strip = op == T_DLESSDASH;
        hd_delim(r);
        if (L->npend == (int)(sizeof L->pend / sizeof *L->pend)) { lx_bad(L, "too many here-documents on one line"); return 0; }
        L->pend[L->npend++] = r;
    }
    **tail = r;
    *tail = &r->next;
    return 1;
}

static node_t* p_andor(lex_t* L);
static node_t* p_command(lex_t* L);

// A list of commands ended by a word like "fi" or "done", by ) or ;; or the end.
static node_t* p_clist(lex_t* L, int empty_ok) {
    skip_nl(L);
    node_t* list = nnew(L, N_LIST, L->ts);
    node_t** tail = &list->kids;
    while (!L->err && !is_term(L)) {
        node_t* a = p_andor(L);
        if (!a) return 0;
        if (!list->kids) list->s = a->s;
        *tail = a;
        tail = &a->next;
        list->e = a->e;
        int t = tok(L);
        if (t == T_SEMI || t == T_AMP) {
            a->bg = t == T_AMP;
            adv(L);
            list->e = L->pe;
        } else if (t != T_NL && !is_term(L)) {
            near(L);
            return 0;
        }
        skip_nl(L);
    }
    if (L->err) return 0;
    if (!list->kids && !empty_ok) {
        near(L);
        return 0;
    }
    return list;
}

// One line's commands at the top: 0 at the end of the text (or an error).
static node_t* p_complete(lex_t* L) {
    skip_nl(L);
    if (tok(L) == T_EOF) return 0;
    node_t* list = nnew(L, N_LIST, L->ts);
    node_t** tail = &list->kids;
    for (;;) {
        node_t* a = p_andor(L);
        if (!a) return 0;
        *tail = a;
        tail = &a->next;
        list->e = a->e;
        int t = tok(L);
        if (t == T_SEMI || t == T_AMP) {
            a->bg = t == T_AMP;
            adv(L);
            list->e = L->pe;
            t = tok(L);
            if (t == T_NL) { adv(L); break; }
            if (t == T_EOF) break;
            continue;
        }
        if (t == T_NL) { adv(L); break; }
        if (t == T_EOF) break;
        near(L);
        return 0;
    }
    return L->err ? 0 : list;
}

static node_t* p_pipeline(lex_t* L) {
    int s = (tok(L), L->ts), bang = 0;
    if (is_word(L, "!")) {
        bang = 1;
        adv(L);
    }
    node_t* c = p_command(L);
    if (!c) return 0;
    if (tok(L) != T_PIPE && !bang) return c;
    node_t* p = nnew(L, N_PIPE, s);
    p->bang = bang;
    p->kids = c;
    node_t** tail = &c->next;
    while (tok(L) == T_PIPE) {
        adv(L);
        skip_nl(L);
        c = p_command(L);
        if (!c) return 0;
        *tail = c;
        tail = &c->next;
    }
    p->e = c->e;
    return p;
}

static node_t* p_andor(lex_t* L) {
    node_t* a = p_pipeline(L);
    if (!a) return 0;
    for (;;) {
        int t = tok(L);
        if (t != T_AND && t != T_OR) return a;
        adv(L);
        skip_nl(L);
        node_t* b = p_pipeline(L);
        if (!b) return 0;
        node_t* x = nnew(L, t == T_AND ? N_AND : N_OR, a->s);
        x->a = a;
        x->b = b;
        x->e = b->e;
        a = x;
    }
}

static node_t* p_if(lex_t* L) {  // at "if" or "elif"
    node_t* x = nnew(L, N_IF, L->ts);
    adv(L);
    if (!(x->a = p_clist(L, 0))) return 0;
    if (!expect(L, "then")) return 0;
    if (!(x->b = p_clist(L, 0))) return 0;
    if (is_word(L, "elif")) {
        if (!(x->c = p_if(L))) return 0;
        x->e = x->c->e;
        return x;
    }
    if (is_word(L, "else")) {
        adv(L);
        if (!(x->c = p_clist(L, 0))) return 0;
    }
    if (!expect(L, "fi")) return 0;
    x->e = L->pe;
    return x;
}

static node_t* p_for(lex_t* L) {
    node_t* x = nnew(L, N_FOR, L->ts);
    adv(L);
    if (tok(L) != T_WORD || !is_name(L->s + L->ts, L->te - L->ts)) { near(L); return 0; }
    x->name = L->s + L->ts;
    x->nlen = L->te - L->ts;
    adv(L);
    skip_nl(L);
    if (is_word(L, "in")) {
        adv(L);
        x->has_in = 1;
        word_t** tail = &x->words;
        while (tok(L) == T_WORD) {
            *tail = wnew(L);
            tail = &(*tail)->next;
            adv(L);
        }
        if (tok(L) == T_SEMI) adv(L);
        else if (tok(L) != T_NL) { near(L); return 0; }
    } else if (tok(L) == T_SEMI) {
        adv(L);
    }
    skip_nl(L);
    if (!expect(L, "do")) return 0;
    if (!(x->b = p_clist(L, 0))) return 0;
    if (!expect(L, "done")) return 0;
    x->e = L->pe;
    return x;
}

static node_t* p_case(lex_t* L) {
    node_t* x = nnew(L, N_CASE, L->ts);
    adv(L);
    if (tok(L) != T_WORD) { near(L); return 0; }
    x->words = wnew(L);
    adv(L);
    skip_nl(L);
    if (!expect(L, "in")) return 0;
    skip_nl(L);
    citem_t** tail = &x->items;
    while (!is_word(L, "esac")) {
        if (L->err) return 0;
        citem_t* it = aalloc(sizeof *it);
        if (tok(L) == T_LPAR) adv(L);
        word_t** pt = &it->pats;
        for (;;) {
            if (tok(L) != T_WORD) { near(L); return 0; }
            *pt = wnew(L);
            pt = &(*pt)->next;
            adv(L);
            if (tok(L) != T_PIPE) break;
            adv(L);
        }
        if (tok(L) != T_RPAR) { near(L); return 0; }
        adv(L);
        skip_nl(L);
        if (tok(L) != T_DSEMI && !is_word(L, "esac") && !(it->body = p_clist(L, 0))) return 0;
        *tail = it;
        tail = &it->next;
        if (tok(L) == T_DSEMI) {
            adv(L);
            skip_nl(L);
        } else if (!is_word(L, "esac")) {
            near(L);
            return 0;
        }
    }
    adv(L);
    x->e = L->pe;
    return x;
}

static int is_funcname(const char* s, int n) {
    int digits = 1;
    for (int i = 0; i < n; i++) {
        int c = (unsigned char)s[i];
        if (!is_namec(c) && c != '-' && c != '.') return 0;
        digits &= is_digit(c);
    }
    return n > 0 && !digits;
}

static node_t* p_simple(lex_t* L) {
    node_t* x = nnew(L, N_SIMPLE, (tok(L), L->ts));
    word_t** at = &x->assigns, **wt = &x->words;
    redir_t** rt = &x->redirs;
    for (;;) {
        int t = tok(L);
        if (is_redir(t)) {
            if (!p_redirect(L, &rt)) return 0;
            continue;
        }
        if (t != T_WORD) break;
        int next = L->anext && L->ts >= L->anext - 1;  // after an alias that ended in a blank
        if (next) L->anext = 0;
        if ((!x->words || next) && alias_try(L)) continue;
        word_t* w = wnew(L);
        int eq = 0;
        while (eq < w->n && w->p[eq] != '=') eq++;
        if (!x->words && eq < w->n && is_name(w->p, eq)) {
            *at = w;
            at = &w->next;
        } else {
            *wt = w;
            wt = &w->next;
        }
        adv(L);
    }
    L->anext = 0;
    if (!x->words && !x->assigns && !x->redirs) {
        near(L);
        return 0;
    }
    x->e = L->pe;
    return x;
}

static node_t* p_command(lex_t* L) {
    if (L->depth >= MAX_DEPTH) { lx_bad(L, "commands nested too deeply"); return 0; }
    L->depth++;
    while (alias_try(L)) {}
    int t = tok(L), s = L->ts;
    node_t* x = 0;
    if (t == T_LPAR) {
        adv(L);
        x = nnew(L, N_SUBSHELL, s);
        if (!(x->a = p_clist(L, 0))) goto fail;
        if (tok(L) != T_RPAR) { near(L); goto fail; }
        adv(L);
    } else if (is_word(L, "{")) {
        adv(L);
        x = nnew(L, N_BRACE, s);
        if (!(x->a = p_clist(L, 0))) goto fail;
        if (!expect(L, "}")) goto fail;
    } else if (is_word(L, "if")) {
        if (!(x = p_if(L))) goto fail;
    } else if (is_word(L, "while") || is_word(L, "until")) {
        x = nnew(L, is_word(L, "while") ? N_WHILE : N_UNTIL, s);
        adv(L);
        if (!(x->a = p_clist(L, 0))) goto fail;
        if (!expect(L, "do")) goto fail;
        if (!(x->b = p_clist(L, 0))) goto fail;
        if (!expect(L, "done")) goto fail;
    } else if (is_word(L, "for")) {
        if (!(x = p_for(L))) goto fail;
    } else if (is_word(L, "case")) {
        if (!(x = p_case(L))) goto fail;
    } else if (is_term(L) && t == T_WORD) {
        near(L);
        goto fail;
    } else {
        int j = L->i;
        if (t == T_WORD) {
            while (j < L->n && (L->s[j] == ' ' || L->s[j] == '\t')) j++;
        }
        if (t == T_WORD && j < L->n && L->s[j] == '(' && is_funcname(L->s + L->ts, L->te - L->ts)) {
            x = nnew(L, N_FUNC, s);
            x->name = L->s + L->ts;
            x->nlen = L->te - L->ts;
            adv(L);
            adv(L);  // (
            if (tok(L) != T_RPAR) { near(L); goto fail; }
            adv(L);
            skip_nl(L);
            int bt = tok(L);
            if (!(bt == T_LPAR || is_word(L, "{") || is_word(L, "if") || is_word(L, "while") || is_word(L, "until") ||
                  is_word(L, "for") || is_word(L, "case"))) {
                near(L);
                goto fail;
            }
            if (!(x->a = p_command(L))) goto fail;
            x->e = x->a->e;
            L->depth--;
            return x;
        }
        L->depth--;
        return p_simple(L);
    }
    {
        redir_t** rt = &x->redirs;
        while (is_redir(tok(L)))
            if (!p_redirect(L, &rt)) goto fail;
    }
    x->e = L->pe;
    L->depth--;
    return x;
fail:
    L->depth--;
    return 0;
}

// The text of x for a shell of its own: its span, with the
// here-documents it uses (whose text may follow the line it ends on),
// and without those of commands around it.
static char* rebuild(node_t* x, int* len) {
    src_t* src = x->src;
    const char* b = src->base;
    str_t out = { 0, 0, 0 };
    int s = x->s, e = x->e, i = s;
    for (hdrec_t* h = src->hdocs; h; h = h->next) {
        if (h->op_at >= s && h->op_at < e) continue;
        if (h->be <= i || h->bs >= e) continue;
        if (h->bs > i) sput(&out, b + i, h->bs - i);
        i = h->be;
    }
    if (i < e) sput(&out, b + i, e - i);
    int nl = 0;
    for (hdrec_t* h = src->hdocs; h; h = h->next) {
        if (h->op_at < s || h->op_at >= e || h->bs < e) continue;
        if (!nl) sputc(&out, '\n');
        nl = 1;
        sput(&out, b + h->bs, h->be - h->bs);
    }
    sputc(&out, '\n');
    *len = out.n;
    return out.s;
}

// ---- Expansion ----

// Where each character of an expanded word came from.
enum {
    M_LIT,     // typed, not quoted
    M_Q,       // quoted (or from an expansion in quotes)
    M_EXP,     // from an expansion outside quotes: split, and wildcards
    M_BRK,     // (no character) a break between fields: "$@"
    M_SOFT,    // (no character) a break if the field has something: $@
    M_EMPTYQ,  // (no character) quotes were here: the field is there even if empty
};
typedef struct {
    char* c;
    unsigned char* m;
    int n, cap;
    int atzero;  // a "$@" with no parameters was here
} xbuf_t;

static void xput(xbuf_t* x, char c, int m) {
    if (x->n + 1 > x->cap) {
        x->cap = x->cap * 2 + 64;
        x->c = xrealloc(x->c, (size_t)x->cap);
        x->m = xrealloc(x->m, (size_t)x->cap);
    }
    x->c[x->n] = c;
    x->m[x->n++] = (unsigned char)m;
}

static void xputs(xbuf_t* x, const char* s, int n, int m) {
    for (int i = 0; i < n; i++) xput(x, s[i], m);
}

static void xfree(xbuf_t* x) {
    free(x->c);
    free(x->m);
    memset(x, 0, sizeof *x);
}

// The word as one string (in the arena): no splitting, no wildcards.
static char* xflat(xbuf_t* x, int* len) {
    char* d = aalloc((size_t)x->n + 1);
    int k = 0;
    for (int i = 0; i < x->n; i++) {
        int m = x->m[i];
        if (m <= M_EXP) d[k++] = x->c[i];
        else if (m == M_BRK || m == M_SOFT) d[k++] = ' ';
    }
    d[k] = 0;
    if (len) *len = k;
    return d;
}

// How the text being expanded is quoted.
enum {
    C_UNQ,    // a word
    C_DQ,     // inside "..."
    C_HD,     // a here-document: like "..." but a " is just a "
    C_ARITH,  // inside $(( )): like a here-document, and quotes go
    C_DQW,    // the word of ${x-word} inside "...": quotes inside it quote
    // These are C_UNQ with tilde expansion (~ is $HOME) at the start:
    C_TILDE,   // a word
    C_ASSIGN,  // the value of an assignment: after each : as well
    C_DECL,    // an argument of export, readonly or local: name=~ is an assignment
};

static void ex_seq(xbuf_t* x, const char* p, int n, int ctx);
static int ex_dollar(xbuf_t* x, const char* p, int i, int n, int q);
static int ex_bq(xbuf_t* x, const char* p, int i, int n, int q);
static void run_capture(const char* text, int n, str_t* out);
static int arith_eval(const char* s, int64_t* out);

// The end of the $..., ${...}, $(...) or $((...)) at p[i].
static int raw_end(const char* p, int i, int n, int dq) {
    src_t src = { p, n, 0, 0, 0, 0, 0 };
    src.hdtail = &src.hdocs;
    lex_t L;
    lx_init(&L, &src, 1);
    L.i = i;
    amark_t m = amark();
    scan_dollar(&L, dq);
    arelease(m);
    if (!L.err) return L.i;
    say("bad substitution: %s", L.emsg);
    sh_abort(2);
    return -1;
}

static int ex_dq(xbuf_t* x, const char* p, int i, int n) {  // after the opening quote
    int start = x->n, az = x->atzero;
    x->atzero = 0;
    while (i < n && p[i] != '"' && !S.ctl) {
        char c = p[i];
        if (c == '\\' && i + 1 < n) {
            char d = p[i + 1];
            if (d == '\n') { i += 2; continue; }
            if (d == '$' || d == '`' || d == '\\' || d == '"') {
                xput(x, d, M_Q);
                i += 2;
                continue;
            }
            xput(x, c, M_Q);
            i++;
        } else if (c == '$') {
            i = ex_dollar(x, p, i, n, 1);
        } else if (c == '`') {
            i = ex_bq(x, p, i, n, 1);
        } else {
            xput(x, c, M_Q);
            i++;
        }
    }
    if (x->n == start && !x->atzero) xput(x, 0, M_EMPTYQ);
    x->atzero = az;
    return i < n ? i + 1 : n;
}

// A ~ at p[i] where a tilde prefix may start: ~ or ~/... is $HOME
// (or / if HOME is unset), quoted. ~name is left alone: there are no
// other users' homes here, and ~+ and ~- are not POSIX.
static int ex_tilde(xbuf_t* x, const char* p, int i, int n, int colons) {
    int j = i + 1;
    if (j < n && p[j] != '/' && !(colons && p[j] == ':')) {
        xput(x, '~', M_LIT);
        return j;
    }
    const char* h = vget("HOME");
    if (!h) h = "/";
    if (*h) xputs(x, h, (int)strlen(h), M_Q);
    else xput(x, 0, M_EMPTYQ);
    return j;
}

static void ex_seq(xbuf_t* x, const char* p, int n, int ctx) {
    int i = 0;
    int tl = -1, colons = 0;  // where a ~ starts a tilde prefix; whether a : starts another
    if (ctx == C_TILDE || ctx == C_ASSIGN) tl = 0;
    if (ctx == C_ASSIGN) colons = 1;
    if (ctx == C_DECL) {
        int k = 0;
        while (k < n && is_namec((unsigned char)p[k])) k++;
        colons = k < n && p[k] == '=' && is_name(p, k);
        tl = colons ? k + 1 : 0;
    }
    if (ctx >= C_TILDE) ctx = C_UNQ;
    int vm = ctx == C_UNQ ? M_LIT : M_Q;
    while (i < n && !S.ctl) {
        char c = p[i];
        if (c == '~' && i == tl) {
            i = ex_tilde(x, p, i, n, colons);
        } else if (c == '\\') {
            if (i + 1 >= n) { xput(x, c, vm); i++; continue; }
            char d = p[i + 1];
            if (d == '\n') { i += 2; continue; }
            if (ctx == C_UNQ || d == '$' || d == '`' || d == '\\' || (d == '"' && ctx == C_DQW)) {
                xput(x, d, M_Q);
                i += 2;
                continue;
            }
            xput(x, c, M_Q);
            i++;
        } else if (c == '\'' && ctx == C_UNQ) {
            int j = i + 1;
            while (j < n && p[j] != '\'') j++;
            if (j == i + 1) xput(x, 0, M_EMPTYQ);
            else xputs(x, p + i + 1, j - i - 1, M_Q);
            i = j < n ? j + 1 : n;
        } else if (c == '"' && (ctx == C_UNQ || ctx == C_DQW)) {
            i = ex_dq(x, p, i + 1, n);
        } else if (c == '"' && ctx == C_ARITH) {
            i++;
        } else if (c == '$') {
            i = ex_dollar(x, p, i, n, ctx != C_UNQ);
        } else if (c == '`') {
            i = ex_bq(x, p, i, n, ctx != C_UNQ);
        } else {
            xput(x, c, vm);
            i++;
            if (c == ':' && colons) tl = i;
        }
    }
}

// A word expanded as one string, in the arena: no splitting or wildcards.
static char* expand_str(const char* p, int n, int ctx, int* len) {
    xbuf_t x = { 0 };
    ex_seq(&x, p, n, ctx);
    char* s = xflat(&x, len);
    xfree(&x);
    return s;
}

static void put_val(xbuf_t* x, const char* s, int n, int q) { xputs(x, s, n, q ? M_Q : M_EXP); }

// $- : the options that are set.
static char* opts_string(char* buf) {
    int k = 0;
    if (S.opt_e) buf[k++] = 'e';
    if (S.opt_f) buf[k++] = 'f';
    if (S.interactive) buf[k++] = 'i';
    if (S.opt_u) buf[k++] = 'u';
    if (S.opt_x) buf[k++] = 'x';
    buf[k] = 0;
    return buf;
}

// The value of parameter name[0..n): a variable, a positional parameter
// or one of the special ones (not @ or *). 0 if it is not set.
static const char* getparam(const char* name, int n, char* buf) {
    if (is_digit((unsigned char)name[0])) {
        int64_t k = 0;
        for (int i = 0; i < n; i++) {
            k = k * 10 + (name[i] - '0');
            if (k > 1000000) return 0;
        }
        if (k == 0) return S.arg0 ? S.arg0 : "sh";
        return k <= S.pc ? S.pv[k - 1] : 0;
    }
    if (n == 1) {
        switch (name[0]) {
        case '#': return itoa64(S.pc, buf);
        case '?': return itoa64(S.last, buf);
        case '$': return itoa64(S.pid, buf);
        case '!': return S.bg ? itoa64(S.bg, buf) : 0;
        case '-': return opts_string(buf);
        }
    }
    var_t* v = vfind(name, n);
    return v ? v->val : 0;
}

static void unset_error(const char* name, int n) {
    char nb[64];
    if (n > 60) n = 60;
    memcpy(nb, name, (size_t)n);
    nb[n] = 0;
    say("%s: parameter not set", nb);
    sh_abort(2);
}

static void ex_at(xbuf_t* x, char which, int q) {
    if (q && which == '@') {
        if (S.pc == 0) x->atzero = 1;
        for (int k = 0; k < S.pc; k++) {
            xput(x, 0, k ? M_BRK : M_EMPTYQ);
            xputs(x, S.pv[k], (int)strlen(S.pv[k]), M_Q);
        }
    } else if (q) {
        const char* f = ifs();
        for (int k = 0; k < S.pc; k++) {
            if (k && *f) xput(x, *f, M_Q);
            xputs(x, S.pv[k], (int)strlen(S.pv[k]), M_Q);
        }
    } else {
        for (int k = 0; k < S.pc; k++) {
            if (k) xput(x, 0, M_SOFT);
            xputs(x, S.pv[k], (int)strlen(S.pv[k]), M_EXP);
        }
    }
}

static void ex_param(xbuf_t* x, const char* name, int n, int q) {
    if (n == 1 && (name[0] == '@' || name[0] == '*')) {
        ex_at(x, name[0], q);
        return;
    }
    char buf[24];
    const char* v = getparam(name, n, buf);
    if (!v) {
        if (S.opt_u) unset_error(name, n);
        return;
    }
    put_val(x, v, (int)strlen(v), q);
}

// The positional parameters joined with spaces (for ${@...}), in the arena.
static char* joined_params(void) {
    str_t b = { 0, 0, 0 };
    sput(&b, "", 0);
    for (int k = 0; k < S.pc; k++) {
        if (k) sputc(&b, ' ');
        sputs(&b, S.pv[k]);
    }
    char* s = adup(b.s, b.n);
    free(b.s);
    return s;
}

static int pmatch(const char* p, const unsigned char* lit, int pn, const char* s, int sn, int fold);

// A pattern expanded: its characters, and which are just themselves.
static void ex_pattern(const char* p, int n, char** pc, unsigned char** pl, int* pn) {
    xbuf_t x = { 0 };
    ex_seq(&x, p, n, C_TILDE);
    char* c = aalloc((size_t)x.n + 1);
    unsigned char* l = aalloc((size_t)x.n + 1);
    int k = 0;
    for (int i = 0; i < x.n; i++) {
        int m = x.m[i];
        if (m == M_EMPTYQ) continue;
        if (m == M_BRK || m == M_SOFT) { c[k] = ' '; l[k++] = 1; continue; }
        c[k] = x.c[i];
        l[k++] = m == M_Q;
    }
    xfree(&x);
    *pc = c;
    *pl = l;
    *pn = k;
}

static void ex_brace(xbuf_t* x, const char* p, int n, int q) {  // the text inside ${ }
    int i = 0, length = 0;
    if (n > 1 && p[0] == '#') {
        int j = 1;
        if (is_name1((unsigned char)p[1])) {
            while (j < n && is_namec((unsigned char)p[j])) j++;
        } else if (is_digit((unsigned char)p[1])) {
            while (j < n && is_digit((unsigned char)p[j])) j++;
        } else if (strchr("@*#?-$!", p[1])) {
            j = 2;
        }
        if (j == n) {
            length = 1;
            i = 1;
        }
    }
    int ns = i;
    if (i < n && is_name1((unsigned char)p[i])) {
        while (i < n && is_namec((unsigned char)p[i])) i++;
    } else if (i < n && is_digit((unsigned char)p[i])) {
        while (i < n && is_digit((unsigned char)p[i])) i++;
    } else if (i < n && strchr("@*#?-$!", p[i])) {
        i++;
    }
    int nl = i - ns;
    const char* name = p + ns;
    if (nl == 0) goto bad;
    int at = nl == 1 && (name[0] == '@' || name[0] == '*');
    char buf[24];
    if (length) {
        if (at) {
            { itoa64(S.pc, buf); put_val(x, buf, (int)strlen(buf), q); }
            return;
        }
        const char* v = getparam(name, nl, buf);
        if (!v && S.opt_u) { unset_error(name, nl); return; }
        char nb[24];
        itoa64(v ? (int64_t)strlen(v) : 0, nb);
        put_val(x, nb, (int)strlen(nb), q);
        return;
    }
    if (i == n) {
        ex_param(x, name, nl, q);
        return;
    }
    int colon = 0;
    if (p[i] == ':') {
        colon = 1;
        i++;
        if (i >= n || !strchr("-=?+", p[i])) goto bad;
    }
    char op = p[i];
    int twice = 0;
    if (op == '%' || op == '#') {
        if (i + 1 < n && p[i + 1] == op) twice = 1;
        i += 1 + twice;
    } else if (op == '-' || op == '=' || op == '?' || op == '+') {
        i++;
    } else {
        goto bad;
    }
    const char* w = p + i;
    int wn = n - i;
    const char* v = at ? (S.pc ? joined_params() : 0) : getparam(name, nl, buf);
    int use_word = colon ? (!v || !*v) : !v;
    int wctx = q ? C_DQW : C_TILDE;
    switch (op) {
    case '-':
        if (use_word) ex_seq(x, w, wn, wctx);
        else if (at) ex_at(x, name[0], q);
        else put_val(x, v, (int)strlen(v), q);
        return;
    case '+':
        if (!use_word) ex_seq(x, w, wn, wctx);
        return;
    case '=':
        if (use_word) {
            if (!is_name(name, nl)) {
                char nb[64];
                int k = nl > 60 ? 60 : nl;
                memcpy(nb, name, (size_t)k);
                nb[k] = 0;
                say("%s: cannot assign in this way", nb);
                sh_abort(2);
                return;
            }
            int len;
            char* s = expand_str(w, wn, wctx, &len);
            if (S.ctl) return;
            if (vsetn(name, nl, s) < 0) {
                sh_abort(2);
                return;
            }
            put_val(x, s, len, q);
        } else if (at) {
            ex_at(x, name[0], q);
        } else {
            put_val(x, v, (int)strlen(v), q);
        }
        return;
    case '?':
        if (use_word) {
            char nb[64];
            int k = nl > 60 ? 60 : nl;
            memcpy(nb, name, (size_t)k);
            nb[k] = 0;
            const char* msg = wn ? expand_str(w, wn, wctx, 0) : colon ? "parameter null or not set" : "parameter not set";
            if (!S.ctl) say("%s: %s", nb, msg);
            sh_abort(2);
        } else if (at) {
            ex_at(x, name[0], q);
        } else {
            put_val(x, v, (int)strlen(v), q);
        }
        return;
    }
    // % %% # ##: the value without the shortest or longest match at its end or start
    if (!v) {
        if (S.opt_u && !at) { unset_error(name, nl); return; }
        v = "";
    }
    char* pc;
    unsigned char* pl;
    int pn;
    v = adup(v, strlen(v));  // the pattern may change the variable
    ex_pattern(w, wn, &pc, &pl, &pn);
    int vn = (int)strlen(v), from = 0, to = vn;
    if (op == '#') {
        for (int k = 0; k <= vn; k++) {
            int len = twice ? vn - k : k;
            if (pmatch(pc, pl, pn, v, len, 0)) { from = len; break; }
        }
    } else {
        for (int k = 0; k <= vn; k++) {
            int start = twice ? k : vn - k;
            if (pmatch(pc, pl, pn, v + start, vn - start, 0)) { to = start; break; }
        }
    }
    put_val(x, v + from, to - from, q);
    return;
bad:
    say("${%s}: bad substitution", adup(p, n));
    sh_abort(2);
}

// A command substitution's output, trailing newlines off, NULs dropped.
static void cmdsub(xbuf_t* x, const char* t, int n, int q, int bq) {
    char* text;
    if (bq) {  // a backslash before $ ` \ (and " in quotes) only quoted it
        text = aalloc((size_t)n + 1);
        int k = 0;
        for (int i = 0; i < n; i++) {
            if (t[i] == '\\' && i + 1 < n && (t[i + 1] == '$' || t[i + 1] == '`' || t[i + 1] == '\\' || (q && t[i + 1] == '"'))) i++;
            text[k++] = t[i];
        }
        n = k;
    } else {
        text = adup(t, n);
    }
    str_t out = { 0, 0, 0 };
    run_capture(text, n, &out);
    int len = out.n;
    while (len > 0 && out.s[len - 1] == '\n') len--;
    for (int i = 0; i < len; i++)
        if (out.s[i]) xput(x, out.s[i], q ? M_Q : M_EXP);
    free(out.s);
}

static int ex_bq(xbuf_t* x, const char* p, int i, int n, int q) {  // at the backquote
    int j = i + 1;
    while (j < n && p[j] != '`') j += p[j] == '\\' ? 2 : 1;
    if (j > n) j = n;
    cmdsub(x, p + i + 1, j - i - 1, q, 1);
    return j < n ? j + 1 : n;
}

static int ex_dollar(xbuf_t* x, const char* p, int i, int n, int q) {  // at the $
    if (i + 1 >= n) {
        xput(x, '$', q ? M_Q : M_LIT);
        return i + 1;
    }
    char c = p[i + 1];
    if (c == '(' || c == '{') {
        int end = raw_end(p, i, n, q);
        if (end < 0) return n;
        if (c == '{') {
            ex_brace(x, p + i + 2, end - 1 - (i + 2), q);
        } else if (i + 2 < n && p[i + 2] == '(') {
            int len;
            char* e = expand_str(p + i + 3, end - 2 - (i + 3), C_ARITH, &len);
            int64_t v;
            if (!S.ctl && arith_eval(e, &v) == 0) {
                char nb[24];
                { itoa64(v, nb); put_val(x, nb, (int)strlen(nb), q); }
            }
        } else {
            cmdsub(x, p + i + 2, end - 1 - (i + 2), q, 0);
        }
        return end;
    }
    if (is_name1((unsigned char)c)) {
        int j = i + 1;
        while (j < n && is_namec((unsigned char)p[j])) j++;
        ex_param(x, p + i + 1, j - i - 1, q);
        return j;
    }
    if (is_digit((unsigned char)c) || strchr("@*#?-$!", c)) {
        ex_param(x, p + i + 1, 1, q);
        return i + 2;
    }
    xput(x, '$', q ? M_Q : M_LIT);
    return i + 1;
}

// ---- Patterns ----

static int fold_c(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int in_class(const char* name, int n, int c) {
#define IS(s) (n == (int)sizeof(s) - 1 && memcmp(name, s, (size_t)n) == 0)
    if (IS("alpha")) return is_alpha(c);
    if (IS("digit")) return is_digit(c);
    if (IS("alnum")) return is_alpha(c) || is_digit(c);
    if (IS("upper")) return c >= 'A' && c <= 'Z';
    if (IS("lower")) return c >= 'a' && c <= 'z';
    if (IS("space")) return c == ' ' || (c >= '\t' && c <= '\r');
    if (IS("blank")) return c == ' ' || c == '\t';
    if (IS("punct")) return c > 32 && c < 127 && !is_alpha(c) && !is_digit(c);
    if (IS("print")) return c >= 32 && c < 127;
    if (IS("graph")) return c > 32 && c < 127;
    if (IS("cntrl")) return c < 32 || c == 127;
    if (IS("xdigit")) return is_digit(c) || (fold_c(c) >= 'a' && fold_c(c) <= 'f');
#undef IS
    return 0;
}

// The [...] at p: 1 if c is in it, 0 if not, -1 if it never closes
// (then the [ is just a [). *used: its length.
static int bracket(const char* p, const unsigned char* lit, int pn, int c, int* used, int fold) {
    int i = 1, neg = 0, hit = 0;
    if (i < pn && !lit[i] && (p[i] == '!' || p[i] == '^')) {
        neg = 1;
        i++;
    }
    int first = 1;
    while (i < pn) {
        if (p[i] == ']' && !lit[i] && !first) {
            *used = i + 1;
            return hit != neg;
        }
        first = 0;
        if (p[i] == '[' && !lit[i] && i + 1 < pn && p[i + 1] == ':') {
            int j = i + 2;
            while (j + 1 < pn && !(p[j] == ':' && p[j + 1] == ']')) j++;
            if (j + 1 < pn) {
                if (in_class(p + i + 2, j - i - 2, c)) hit = 1;
                i = j + 2;
                continue;
            }
        }
        int lo = (unsigned char)p[i], hi = lo;
        if (i + 2 < pn && p[i + 1] == '-' && !lit[i + 1] && !(p[i + 2] == ']' && !lit[i + 2])) {
            hi = (unsigned char)p[i + 2];
            i += 3;
        } else {
            i++;
        }
        if (c >= lo && c <= hi) hit = 1;
        if (fold && fold_c(c) >= fold_c(lo) && fold_c(c) <= fold_c(hi)) hit = 1;
    }
    return -1;
}

// Whether s[0..sn) matches the pattern p[0..pn); lit[i] says p[i] is just
// itself. fold: letters match in either case (as file names do here).
static int pmatch(const char* p, const unsigned char* lit, int pn, const char* s, int sn, int fold) {
    int pi = 0, si = 0, star_p = -1, star_s = 0;
    while (si < sn) {
        int ok = 0;
        if (pi < pn) {
            char c = p[pi];
            int sc = (unsigned char)s[si];
            if (!lit[pi] && c == '*') {
                star_p = ++pi;
                star_s = si;
                continue;
            }
            if (!lit[pi] && c == '?') {
                ok = 1;
                pi++;
            } else {
                int used = 0, r = -1;
                if (!lit[pi] && c == '[') r = bracket(p + pi, lit + pi, pn - pi, sc, &used, fold);
                if (r >= 0) {
                    ok = r;
                    pi += used;
                } else if ((unsigned char)c == sc || (fold && fold_c((unsigned char)c) == fold_c(sc))) {
                    ok = 1;
                    pi++;
                }
            }
        }
        if (ok) {
            si++;
            continue;
        }
        if (star_p < 0) return 0;
        pi = star_p;
        si = ++star_s;
    }
    while (pi < pn && !lit[pi] && p[pi] == '*') pi++;
    return pi == pn;
}

// ---- Fields and wildcards ----

#define PBUF 512

static int path_cmp(const char* a, const char* b) {
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (shos_fold_names) x = fold_c(x), y = fold_c(y);
        if (x != y) return x - y;
        if (!*a) break;
    }
    return strcmp(a, b);
}

static void gwalk(char* path, int plen, const char* p, const unsigned char* lit, int pn, argv_t* out) {
    if (pn == 0) {
        av_add(out, adup(path, plen));
        return;
    }
    int k = 0, wild = 0;
    while (k < pn && p[k] != '/') {
        if (!lit[k] && (p[k] == '*' || p[k] == '?' || p[k] == '[')) wild = 1;
        k++;
    }
    int last = k == pn;
    if (plen + k + 2 >= PBUF) return;
    if (!wild) {
        memcpy(path + plen, p, (size_t)k);
        path[plen + k] = 0;
        if (last) {
            long size;
            if (shos_stat(path, &size) != SHS_NONE) av_add(out, adup(path, plen + k));
        } else {
            path[plen + k] = '/';
            gwalk(path, plen + k + 1, p + k + 1, lit + k + 1, pn - k - 1, out);
        }
        return;
    }
    char dir[PBUF];
    if (plen == 0) {
        dir[0] = '.';
        dir[1] = 0;
    } else {
        memcpy(dir, path, (size_t)plen);
        dir[plen > 1 ? plen - 1 : plen] = 0;
    }
    int cursor = 0, isdir;
    char name[PBUF];
    while (shos_readdir(dir, &cursor, name, sizeof name, &isdir) > 0) {
        int nl = (int)strlen(name);
        if (name[0] == '.' && (nl == 1 || (nl == 2 && name[1] == '.'))) continue;
        if (name[0] == '.' && p[0] != '.') continue;
        if (!pmatch(p, lit, k, name, nl, shos_fold_names)) continue;
        if (!last && !isdir) continue;
        if (plen + nl + 2 >= PBUF) continue;
        memcpy(path + plen, name, (size_t)nl);
        if (last) {
            av_add(out, adup(path, plen + nl));
        } else {
            path[plen + nl] = '/';
            gwalk(path, plen + nl + 1, p + k + 1, lit + k + 1, pn - k - 1, out);
        }
    }
}

// One field done: its wildcards matched against file names, or as it is.
static void emit(xbuf_t* f, argv_t* out) {
    int wild = 0;
    if (!S.opt_f)
        for (int i = 0; i < f->n; i++)
            if (f->m[i] != M_Q && (f->c[i] == '*' || f->c[i] == '?' || f->c[i] == '[')) wild = 1;
    if (wild) {
        unsigned char* lit = aalloc((size_t)f->n + 1);
        for (int i = 0; i < f->n; i++) lit[i] = f->m[i] == M_Q;
        char path[PBUF];
        int start = out->n;
        gwalk(path, 0, f->c, lit, f->n, out);
        if (out->n > start) {
            for (int i = start + 1; i < out->n; i++) {
                char* t = out->v[i];
                int j = i;
                while (j > start && path_cmp(out->v[j - 1], t) > 0) {
                    out->v[j] = out->v[j - 1];
                    j--;
                }
                out->v[j] = t;
            }
            f->n = 0;
            return;
        }
    }
    av_add(out, adup(f->c ? f->c : "", f->n));
    f->n = 0;
}

static int is_ifs_ws(char c) { return c == ' ' || c == '\t' || c == '\n'; }

// Splits an expanded word into fields at the characters of IFS that
// expansions gave.
static void x_fields(xbuf_t* x, argv_t* out) {
    const char* sep = ifs();
    xbuf_t f = { 0 };
    int have = 0, wsend = 0;
    for (int k = 0; k < x->n; k++) {
        char c = x->c[k];
        int m = x->m[k];
        if (m == M_EXP && c && strchr(sep, c)) {
            if (is_ifs_ws(c)) {
                if (have) {
                    emit(&f, out);
                    have = 0;
                    wsend = 1;
                }
            } else {
                if (have || !wsend) emit(&f, out);
                have = wsend = 0;
            }
            continue;
        }
        if (m == M_BRK) {
            emit(&f, out);
            have = 1;
            wsend = 0;
            continue;
        }
        if (m == M_SOFT) {
            if (have) {
                emit(&f, out);
                have = 0;
                wsend = 1;
            }
            continue;
        }
        if (m == M_EMPTYQ) {
            have = 1;
            wsend = 0;
            continue;
        }
        xput(&f, c, m);
        have = 1;
        wsend = 0;
    }
    if (have) emit(&f, out);
    xfree(&f);
}

// Nothing in the word needs expanding.
static int plain(const char* p, int n) {
    for (int i = 0; i < n; i++)
        if (strchr("\\'\"$`*?[~", p[i])) return 0;
    return 1;
}

// Whether the command is one whose name=value arguments are expanded
// as assignments (export x=~/bin).
static int is_decl(const char* s) {
    return !strcmp(s, "export") || !strcmp(s, "readonly") || !strcmp(s, "local");
}

// The words expanded into fields. -1 if an error stopped it.
static int expand_words(word_t* w, argv_t* out) {
    int first = out->n, ctx = C_TILDE;
    for (; w; w = w->next) {
        if (out->n == first + 1 && ctx == C_TILDE && is_decl(out->v[first])) ctx = C_DECL;
        if (plain(w->p, w->n)) {
            av_add(out, adup(w->p, w->n));
            continue;
        }
        xbuf_t x = { 0 };
        ex_seq(&x, w->p, w->n, ctx);
        if (S.ctl) {
            xfree(&x);
            return -1;
        }
        x_fields(&x, out);
        xfree(&x);
    }
    return S.ctl ? -1 : 0;
}

// ---- Arithmetic ----

typedef struct {
    const char* s;
    int i, err, noeval, depth;
} ar_t;

static int64_t ar_assign(ar_t* a);

static void ar_ws(ar_t* a) {
    while (a->s[a->i] == ' ' || a->s[a->i] == '\t' || a->s[a->i] == '\n') a->i++;
}

static void ar_error(ar_t* a, const char* what) {
    if (a->err) return;
    a->err = 1;
    say("%s: %s", a->s, what);
}

// A number in C's way of writing them: 0x1f, 017, 15.
static int64_t ar_number(ar_t* a, const char* s, int* used) {
    uint64_t v = 0;
    int i = 0, base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        i = 2;
    } else if (s[0] == '0') {
        base = 8;
    }
    int start = i;
    for (;; i++) {
        int c = (unsigned char)s[i], d;
        if (is_digit(c)) d = c - '0';
        else if (fold_c(c) >= 'a' && fold_c(c) <= 'z') d = fold_c(c) - 'a' + 10;
        else if (c == '_') d = 99;
        else break;
        if (d >= base) {
            ar_error(a, "value too great for base");
            break;
        }
        v = v * (uint64_t)base + (uint64_t)d;
    }
    if (base == 16 && i == start) ar_error(a, "invalid number");
    *used = i;
    return (int64_t)v;
}

// A variable's value as a number (its value may itself be an expression).
static int64_t ar_var(ar_t* a, const char* name, int n) {
    var_t* v = vfind(name, n);
    if (!v || !v->val || !*v->val) {
        if ((!v || !v->val) && S.opt_u && !a->noeval) {
            unset_error(name, n);
            a->err = 1;
        }
        return 0;
    }
    if (a->depth > 32) {
        ar_error(a, "expression recursion level exceeded");
        return 0;
    }
    ar_t b = { v->val, 0, 0, a->noeval, a->depth + 1 };
    int64_t r = ar_assign(&b);
    ar_ws(&b);
    if (!b.err && b.s[b.i]) ar_error(&b, "arithmetic syntax error");
    if (b.err) a->err = 1;
    return r;
}

static void ar_store(ar_t* a, const char* name, int n, int64_t v) {
    if (a->noeval || a->err) return;
    char nb[24];
    if (vsetn(name, n, itoa64(v, nb)) < 0) {
        a->err = 1;
        sh_abort(2);
    }
}

static int64_t ar_unary(ar_t* a) {
    ar_ws(a);
    const char* s = a->s + a->i;
    if (a->err) return 0;
    if ((s[0] == '+' || s[0] == '-') && s[1] == s[0]) {  // ++x --x
        a->i += 2;
        ar_ws(a);
        int j = a->i;
        while (is_namec((unsigned char)a->s[j])) j++;
        if (j == a->i || is_digit((unsigned char)a->s[a->i])) {
            ar_error(a, "arithmetic syntax error");
            return 0;
        }
        int64_t v = ar_var(a, a->s + a->i, j - a->i);
        v = (int64_t)((uint64_t)v + (s[0] == '+' ? 1u : (uint64_t)-1));
        ar_store(a, a->s + a->i, j - a->i, v);
        a->i = j;
        return v;
    }
    switch (s[0]) {
    case '+': a->i++; return ar_unary(a);
    case '-': a->i++; return (int64_t)(0 - (uint64_t)ar_unary(a));
    case '!': a->i++; return !ar_unary(a);
    case '~': a->i++; return ~ar_unary(a);
    case '(': {
        a->i++;
        int64_t v = ar_assign(a);
        while (!a->err) {  // the comma operator
            ar_ws(a);
            if (a->s[a->i] != ',') break;
            a->i++;
            v = ar_assign(a);
        }
        ar_ws(a);
        if (a->s[a->i] != ')') {
            ar_error(a, "missing ')'");
            return 0;
        }
        a->i++;
        return v;
    }
    }
    if (is_digit((unsigned char)s[0])) {
        int used;
        int64_t v = ar_number(a, s, &used);
        a->i += used;
        return v;
    }
    if (is_name1((unsigned char)s[0])) {
        int j = a->i;
        while (is_namec((unsigned char)a->s[j])) j++;
        const char* name = a->s + a->i;
        int n = j - a->i;
        a->i = j;
        int64_t v = ar_var(a, name, n);
        ar_ws(a);
        const char* t = a->s + a->i;
        if ((t[0] == '+' || t[0] == '-') && t[1] == t[0]) {  // x++ x--
            a->i += 2;
            ar_store(a, name, n, (int64_t)((uint64_t)v + (t[0] == '+' ? 1u : (uint64_t)-1)));
        }
        return v;
    }
    ar_error(a, s[0] ? "arithmetic syntax error" : "operand expected");
    return 0;
}

enum { B_NONE, B_MUL, B_DIV, B_MOD, B_ADD, B_SUB, B_SHL, B_SHR, B_LT, B_LE, B_GT, B_GE, B_EQ, B_NE, B_AND, B_XOR, B_OR, B_LAND, B_LOR };

// The binary operator at a->i: its kind, precedence and length.
static int ar_binop(ar_t* a, int* prec, int* len) {
    ar_ws(a);
    const char* s = a->s + a->i;
    char c = s[0], d = s[0] ? s[1] : 0, e = d ? s[2] : 0;
    *len = 2;
    switch (c) {
    case '*': if (d == '=') return B_NONE; *prec = 10; *len = 1; return B_MUL;
    case '/': if (d == '=') return B_NONE; *prec = 10; *len = 1; return B_DIV;
    case '%': if (d == '=') return B_NONE; *prec = 10; *len = 1; return B_MOD;
    case '+': if (d == '=' || d == '+') return B_NONE; *prec = 9; *len = 1; return B_ADD;
    case '-': if (d == '=' || d == '-') return B_NONE; *prec = 9; *len = 1; return B_SUB;
    case '<':
        if (d == '<') { if (e == '=') return B_NONE; *prec = 8; return B_SHL; }
        *prec = 7;
        if (d == '=') return B_LE;
        *len = 1;
        return B_LT;
    case '>':
        if (d == '>') { if (e == '=') return B_NONE; *prec = 8; return B_SHR; }
        *prec = 7;
        if (d == '=') return B_GE;
        *len = 1;
        return B_GT;
    case '=': if (d != '=') return B_NONE; *prec = 6; return B_EQ;
    case '!': if (d != '=') return B_NONE; *prec = 6; return B_NE;
    case '&':
        if (d == '&') { *prec = 2; return B_LAND; }
        if (d == '=') return B_NONE;
        *prec = 5; *len = 1; return B_AND;
    case '^': if (d == '=') return B_NONE; *prec = 4; *len = 1; return B_XOR;
    case '|':
        if (d == '|') { *prec = 1; return B_LOR; }
        if (d == '=') return B_NONE;
        *prec = 3; *len = 1; return B_OR;
    }
    return B_NONE;
}

static int64_t ar_apply(ar_t* a, int op, int64_t l, int64_t r) {
    uint64_t ul = (uint64_t)l, ur = (uint64_t)r;
    switch (op) {
    case B_MUL: return (int64_t)(ul * ur);
    case B_DIV:
    case B_MOD:
        if (r == 0) {
            if (!a->noeval) ar_error(a, "division by zero");
            return 0;
        }
        if (l == INT64_MIN && r == -1) return op == B_DIV ? INT64_MIN : 0;
        return op == B_DIV ? l / r : l % r;
    case B_ADD: return (int64_t)(ul + ur);
    case B_SUB: return (int64_t)(ul - ur);
    case B_SHL: return (int64_t)(ul << (ur & 63));
    case B_SHR: return l >> (ur & 63);
    case B_LT: return l < r;
    case B_LE: return l <= r;
    case B_GT: return l > r;
    case B_GE: return l >= r;
    case B_EQ: return l == r;
    case B_NE: return l != r;
    case B_AND: return l & r;
    case B_XOR: return l ^ r;
    case B_OR: return l | r;
    }
    return 0;
}

static int64_t ar_bin(ar_t* a, int minprec) {
    int64_t l = ar_unary(a);
    while (!a->err) {
        int prec, len, op = ar_binop(a, &prec, &len);
        if (op == B_NONE || prec < minprec) break;
        a->i += len;
        if (op == B_LAND || op == B_LOR) {
            int skip = op == B_LAND ? !l : l != 0;
            a->noeval += skip;
            int64_t r = ar_bin(a, prec + 1);
            a->noeval -= skip;
            l = op == B_LAND ? (l && r) : (l || r);
        } else {
            int64_t r = ar_bin(a, prec + 1);
            l = ar_apply(a, op, l, r);
        }
    }
    return l;
}

static int64_t ar_cond(ar_t* a) {
    int64_t c = ar_bin(a, 1);
    ar_ws(a);
    if (a->err || a->s[a->i] != '?') return c;
    a->i++;
    a->noeval += !c;
    int64_t t = ar_assign(a);
    a->noeval -= !c;
    ar_ws(a);
    if (a->s[a->i] != ':') {
        ar_error(a, "expected ':'");
        return 0;
    }
    a->i++;
    a->noeval += c != 0;
    int64_t f = ar_cond(a);
    a->noeval -= c != 0;
    return c ? t : f;
}

static int64_t ar_assign(ar_t* a) {
    ar_ws(a);
    int j = a->i;
    if (is_name1((unsigned char)a->s[j])) {
        while (is_namec((unsigned char)a->s[j])) j++;
        int k = j;
        while (a->s[k] == ' ' || a->s[k] == '\t') k++;
        const char* o = a->s + k;
        int op = -1, len = 0;
        if (o[0] == '=' && o[1] != '=') { op = B_NONE; len = 1; }
        else if (o[0] && o[1] == '=' && strchr("*/%+-&^|", o[0])) {
            static const char ops[] = "*/%+-&^|";
            static const int kinds[] = { B_MUL, B_DIV, B_MOD, B_ADD, B_SUB, B_AND, B_XOR, B_OR };
            op = kinds[strchr(ops, o[0]) - ops];
            len = 2;
        } else if ((o[0] == '<' || o[0] == '>') && o[1] == o[0] && o[2] == '=') {
            op = o[0] == '<' ? B_SHL : B_SHR;
            len = 3;
        }
        if (op >= 0) {
            const char* name = a->s + a->i;
            int n = j - a->i;
            a->i = k + len;
            int64_t r = ar_assign(a);
            if (op != B_NONE) r = ar_apply(a, op, ar_var(a, name, n), r);
            ar_store(a, name, n, r);
            return r;
        }
    }
    return ar_cond(a);
}

// Works out $(( s )): 0, or -1 when an error was said (and stops the command).
static int arith_eval(const char* s, int64_t* out) {
    ar_t a = { s, 0, 0, 0, 0 };
    int64_t v = ar_assign(&a);
    while (!a.err) {
        ar_ws(&a);
        if (s[a.i] != ',') break;
        a.i++;
        v = ar_assign(&a);
    }
    ar_ws(&a);
    if (!a.err && s[a.i]) ar_error(&a, "arithmetic syntax error");
    if (a.err) {
        sh_abort(2);
        return -1;
    }
    *out = v;
    return 0;
}

// ---- Running commands ----

#define E_BADF 9
#define E_PIPE 32
#define SIG_PIPE 13
#define MAX_RSAVE  10  // descriptors one command's redirections may move
#define MAX_OPEN   10  // files one program's redirections may open
#define MAX_STAGES 32  // commands in a pipeline

static int run(node_t* x);
static int run_text(const char* text, int n, int eof_ok, int* more_at, int top);
static int text_read;  // the next run_text's text was read before: put in no aliases
static const sh_builtin_t* core_find(const char* name);
static const sh_builtin_t* ext_find(const char* name);
static int b_exec(int argc, char** argv);

static int in_stage;  // a builtin is writing into a pipeline in place of a program

// Stops at a Ctrl+C at the prompt. Whether to stop.
static int stop(void) {
    if (sh_interrupted && !S.ctl) S.ctl = CTL_INTR;
    return S.ctl;
}

// ---- Traps ----

// What trap set for each signal (0 is EXIT): 0 for the default, "" to
// ignore it, or the commands to run when it comes. shos's handler only
// marks a caught signal pending; its commands run between commands (at
// the end of run, and when wait is cut short), never inside one.
#define NTRAP 32
volatile char sh_trap_pending[NTRAP];
volatile int sh_trap_any;
static char* traps[NTRAP];
static unsigned start_ignored;  // signals ignored when the shell started
static int in_trap;             // running a trap's commands: no other starts
static int trap_last;           // $? before them, for a plain exit in them

static const char* const trap_names[NTRAP] = {
    "EXIT", "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE", "KILL", "USR1",
    "SEGV", "USR2", "PIPE", "ALRM", "TERM", [17] = "CHLD", "CONT", "STOP", "TSTP",
    "TTIN", "TTOU", [28] = "WINCH",
};

// A condition as trap takes it: a number, or a name in either case, with
// or without SIG. Its number, or -1.
static int trap_cond(const char* s) {
    if (is_digit((unsigned char)*s)) {
        int v = 0;
        for (; is_digit((unsigned char)*s) && v < NTRAP; s++) v = v * 10 + *s - '0';
        return !*s && v < NTRAP && trap_names[v] ? v : -1;
    }
    if (fold_c(s[0]) == 's' && fold_c(s[1]) == 'i' && fold_c(s[2]) == 'g') s += 3;
    for (int k = 0; k < NTRAP; k++) {
        const char* n = trap_names[k];
        if (!n) continue;
        int i = 0;
        while (n[i] && fold_c(s[i]) == fold_c(n[i])) i++;
        if (!n[i] && !s[i]) return k;
    }
    return -1;
}

// The first signal waiting for its commands, or 0.
static int trap_sig(void) {
    for (int k = 1; k < NTRAP; k++)
        if (sh_trap_pending[k]) return k;
    return 0;
}

// Runs a trap's commands. $? is put back afterwards, unless they exit.
static void run_action(const char* action) {
    char* t = xstrdup(action);  // they may set the trap again as they run
    int last = S.last, was = trap_last;
    trap_last = last;
    in_trap++;
    run_text(t, (int)strlen(t), 1, 0, 0);
    in_trap--;
    trap_last = was;
    free(t);
    if (S.ctl != CTL_EXIT) S.last = last;
}

// Runs the commands of the signals that came, if nothing is under way
// (a trap's own commands, or a break, return or exit going on).
static void run_traps(void) {
    if (in_trap) return;
    while (sh_trap_any && !S.ctl) {
        sh_trap_any = 0;
        for (int k = 1; k < NTRAP && !S.ctl; k++) {
            if (!sh_trap_pending[k]) continue;
            sh_trap_pending[k] = 0;
            if (traps[k] && *traps[k]) run_action(traps[k]);
        }
    }
    if (trap_sig()) sh_trap_any = 1;  // left for later by a break or an exit
}

// The EXIT trap, as the shell ends with status st: the status it ends
// with after it (its own exit's, if it runs one). It runs once.
static int exit_trap(int st) {
    char* t = traps[0];
    if (!t) return st;
    traps[0] = 0;
    int ctl = S.ctl;
    S.ctl = CTL_NONE;
    S.last = st;
    if (*t) run_action(t);
    if (S.ctl == CTL_EXIT) st = S.exit_status;
    S.ctl = ctl;
    free(t);
    return st;
}

// A copy of the shell (a subshell) keeps what was ignored and forgets
// the rest, as shos_fork does for the signals themselves.
static void traps_forget(void) {
    for (int k = 0; k < NTRAP; k++) {
        if (traps[k] && *traps[k]) {
            free(traps[k]);
            traps[k] = 0;
        }
        sh_trap_pending[k] = 0;
    }
    sh_trap_any = 0;
    in_trap = 0;
}

static void write_all(int fd, const char* s, int n) {
    while (n > 0) {
        int w = shos_write(fd, s, (size_t)n);
        if (w == -E_INTR) continue;
        if (w <= 0) return;
        s += w;
        n -= w;
    }
}

// What the shell's own commands write. Inside $( ) standard output is
// collected; a reader that has gone ends a shell that is not the prompt's,
// as the signal would.
static void bout(int fd, const char* s, int n) {
    if (fd == 1 && S.cap) {
        sput(S.cap, s, n);
        return;
    }
    while (n > 0) {
        int w = shos_write(fd, s, (size_t)n);
        if (w == -E_INTR) continue;
        if (w <= 0) {
            if (w == -E_PIPE && !in_stage && !S.interactive && !S.ctl) {
                S.ctl = CTL_EXIT;
                S.exit_status = 128 + SIG_PIPE;
            } else if (w < 0 && w != -E_PIPE && !S.wfail) {
                S.wfail = 1;
                say("write error: %s", shos_strerror("", -w));
            }
            return;
        }
        s += w;
        n -= w;
    }
}

static void put_quoted(str_t* b, const char* s) {
    sputc(b, '\'');
    for (; *s; s++) {
        if (*s == '\'') sputs(b, "'\\''");
        else sputc(b, *s);
    }
    sputc(b, '\'');
}

static int needs_quote(const char* s) {
    if (!*s) return 1;
    for (; *s; s++)
        if (!is_namec((unsigned char)*s) && !strchr("./=:,+-@%^", *s)) return 1;
    return 0;
}

// set -x: the command about to run.
static void trace(char** v, int n) {
    str_t t = { 0, 0, 0 };
    sputc(&t, '+');
    for (int i = 0; i < n; i++) {
        sputc(&t, ' ');
        if (needs_quote(v[i])) put_quoted(&t, v[i]);
        else sputs(&t, v[i]);
    }
    sputc(&t, '\n');
    bout(2, t.s, t.n);
    free(t.s);
}

static void close_all(int* fds, int n) {
    for (int i = 0; i < n; i++) shos_close(fds[i]);
}

// ---- Redirections ----

// A here-document's text: tabs taken off with <<-, expanded unless its
// delimiter was quoted.
static char* hd_text(redir_t* r, int* len) {
    const char* b = r->body;
    int n = r->blen;
    if (r->strip) {
        char* t = aalloc((size_t)n + 1);
        int k = 0, bol = 1;
        for (int i = 0; i < n; i++) {
            if (bol && b[i] == '\t') continue;
            bol = b[i] == '\n';
            t[k++] = b[i];
        }
        b = t;
        n = k;
    }
    if (r->quoted) {
        *len = n;
        return adup(b, n);
    }
    return expand_str(b, n, C_HD, len);
}

static int fork_shell(const int fds[3], int how, int lead);

// A here-document as the read end of a pipe, or -1 (said). One bigger
// than a pipe holds is written by a copy of the shell, since its reader
// has not started yet.
static int hd_pipe(redir_t* r) {
    int len;
    char* t = hd_text(r, &len);
    if (S.ctl) return -1;
    int p[2], e = shos_pipe(p);
    if (e < 0) {
        say("pipe: %s", shos_strerror("pipe", -e));
        return -1;
    }
    if (len <= HEREDOC_MAX) {
        write_all(p[1], t, len);
    } else {
        int fds[3] = { 0, p[1], 2 };
        int id = fork_shell(fds, SHJ_SAME, 0);
        if (id == 0) {
            write_all(1, t, len);
            shos_exit(0);
        }
        if (id < 0) {
            shos_close(p[0]);
            shos_close(p[1]);
            return -1;
        }
    }
    shos_close(p[1]);
    return p[0];
}

static int open_redir(redir_t* r, const char* path) {
    int how = r->op == T_LESS ? SHO_READ : r->op == T_DGREAT ? SHO_APPEND : r->op == T_LESSGREAT ? SHO_RDWR : SHO_WRITE;
    int fd = shos_open(path, how);
    if (fd < 0) say("%s: %s", path, shos_strerror(path, -fd));
    return fd;
}

// The word of <& or >&: a descriptor 0-9, -1 for -, or -2.
static int dup_target(const char* w) {
    if (w[0] == '-' && !w[1]) return -1;
    if (is_digit((unsigned char)w[0]) && !w[1]) return w[0] - '0';
    return -2;
}

// Descriptors moved out of the way while a command's redirections are in
// force, to be put back after.
typedef struct {
    struct { int fd, slot; } v[MAX_RSAVE];  // slot -1: fd was not open
    int n;
} rsaves_t;

static int save_fd(rsaves_t* sv, int fd, int avoid) {
    for (int i = 0; i < sv->n; i++)
        if (sv->v[i].fd == fd) return 0;
    int s = -1;
    for (int k = SHOS_SAVE_FIRST; k < SHOS_SAVE_END; k++) {
        if (!(S.slots & (1 << k)) && k != avoid) {
            s = k;
            break;
        }
    }
    if (sv->n == MAX_RSAVE || s < 0) {
        say("too many redirections at once");
        return -1;
    }
    if (shos_dup2(fd, s) < 0) s = -1;
    else S.slots |= 1 << s;
    sv->v[sv->n].fd = fd;
    sv->v[sv->n++].slot = s;
    return 0;
}

static void restore_redirs(rsaves_t* sv) {
    while (sv->n) {
        sv->n--;
        int fd = sv->v[sv->n].fd, s = sv->v[sv->n].slot;
        if (s < 0) {
            shos_close(fd);
        } else {
            shos_dup2(s, fd);
            shos_close(s);
            S.slots &= ~(1 << s);
        }
    }
}

// exec with no program: the redirections stay.
static void keep_redirs(rsaves_t* sv) {
    for (int i = 0; i < sv->n; i++) {
        int s = sv->v[i].slot;
        if (s >= 0) {
            shos_close(s);
            S.slots &= ~(1 << s);
        }
    }
    sv->n = 0;
}

// Redirections for something that runs inside the shell. 0, or -1 when
// one failed (said, and what was done is undone).
static int apply_redirs(redir_t* r, rsaves_t* sv) {
    amark_t m = amark();
    for (; r; r = r->next) {
        int src;
        if (r->op == T_DLESS || r->op == T_DLESSDASH) {
            src = hd_pipe(r);
        } else {
            char* w = expand_str(r->p, r->n, C_TILDE, 0);
            if (S.ctl) goto fail;
            if (r->op == T_LESSAND || r->op == T_GREATAND) {
                int d = dup_target(w);
                if (d == -2) {
                    say("%s: bad file descriptor", w);
                    goto fail;
                }
                if (save_fd(sv, r->fd, -1) < 0) goto fail;
                if (d < 0) {
                    shos_close(r->fd);
                } else if (d != r->fd && shos_dup2(d, r->fd) < 0) {
                    say("%d: bad file descriptor", d);
                    goto fail;
                }
                continue;
            }
            src = open_redir(r, w);
        }
        if (src < 0) goto fail;
        if (save_fd(sv, r->fd, src) < 0) {
            shos_close(src);
            goto fail;
        }
        if (src != r->fd) {
            shos_dup2(src, r->fd);
            shos_close(src);
        }
    }
    arelease(m);
    return 0;
fail:
    arelease(m);
    restore_redirs(sv);
    return -1;
}

// Redirections for a program: fds (the shell's descriptors that become
// its 0, 1 and 2) and fd3 are changed; the files opened for it go in
// opened[], to be closed once it has started. 0, or -1 (said).
static int prog_fds(redir_t* r, int fds[3], int* fd3, int* opened, int* nopen) {
    for (; r; r = r->next) {
        int fd;
        if (r->op == T_DLESS || r->op == T_DLESSDASH) {
            fd = hd_pipe(r);
        } else {
            char* w = expand_str(r->p, r->n, C_TILDE, 0);
            if (S.ctl) goto fail;
            if (r->op == T_LESSAND || r->op == T_GREATAND) {
                int d = dup_target(w);
                if (d == -2) {
                    say("%s: bad file descriptor", w);
                    goto fail;
                }
                int v = d < 0 ? -1 : d <= 2 ? fds[d] : d == 3 && *fd3 >= 0 ? *fd3 : d;
                if (r->fd <= 2) fds[r->fd] = v;
                else if (r->fd == 3) *fd3 = v;
                continue;
            }
            fd = open_redir(r, w);
        }
        if (fd < 0) goto fail;
        if (*nopen == MAX_OPEN) {
            shos_close(fd);
            say("too many redirections at once");
            goto fail;
        }
        opened[(*nopen)++] = fd;
        if (r->fd <= 2) fds[r->fd] = fd;
        else if (r->fd == 3) *fd3 = fd;
        // other descriptors: the file is made, and that is all
    }
    return 0;
fail:
    close_all(opened, *nopen);
    *nopen = 0;
    return -1;
}

// ---- Programs and shells of their own ----

// Waits for a task: its status, 128 + the signal if one ended it.
// report: say a signal that ended it (once a command line); 2, a stage
// before a pipeline's last, whose SIGPIPE is no news and must not hide
// the status of the line.
// stoppable: a Ctrl+C at the prompt, or a signal trap catches, stops the
// waiting (wait), with 128 + that signal.
static int wait_cut;  // wait_task stopped waiting: the task goes on
static int wait_task(int id, int report, int stoppable) {
    int sig = 0, st;
    wait_cut = 0;
    while ((st = shos_wait(id, &sig)) == -E_INTR) {
        wait_cut = stoppable;
        if (stoppable && sh_interrupted) return 128 + SIG_INT;
        if (stoppable && sh_trap_any && !in_trap) return 128 + trap_sig();
        wait_cut = 0;
    }
    if (st < 0) return 127;
    if (!sig) return st;
    if (report && S.interactive && !S.sig_reported && !(report == 2 && sig == SIG_PIPE)) {
        S.sig_reported = 1;
        if (S.front && S.front->report_signal) S.front->report_signal(sig);
    }
    if (sig == SIG_INT && S.interactive && !S.ctl) S.ctl = CTL_INTR;
    return 128 + sig;
}

// ---- Jobs (the prompt's own shell) ----

// A job that was stopped in the foreground (Ctrl+Z), or started with &.
// jobs, fg, bg and kill %n find them here. A job whose tasks have all
// ended stays until it has been said (Done) at a prompt, or by jobs.
#define MAX_JOBS 32
#define SIG_HUP 1
#define SIG_KILL 9
#define SIG_TERM 15
#define SIG_CONT 18
#define SIG_TSTP 20
typedef struct {
    int num;      // [num], as jobs shows it
    int lead;     // its leader's id, which is the job's
    int last;     // the task whose status is the job's: a pipeline's last
    int stopped;
    int used;     // when it last stopped, or was started or continued
    char* text;   // the command, as typed
    int sig;      // the signal that stopped it
    int ended;    // none of its tasks is alive; status is last's
    int status;
} job_t;
static job_t jobs[MAX_JOBS];
static int njobs, job_clock;

static void job_del(int k) {
    free(jobs[k].text);
    memmove(jobs + k, jobs + k + 1, (size_t)(njobs - k - 1) * sizeof *jobs);
    njobs--;
}

static int job_of(int lead) {
    for (int k = 0; k < njobs; k++)
        if (jobs[k].lead == lead) return k;
    return -1;
}

// text is taken (malloc'd). The oldest is forgotten when there is no room.
static int job_add(int lead, int last, char* text, int stopped) {
    if (njobs == MAX_JOBS) job_del(0);
    int num = 1;
    for (int k = 0; k < njobs; k++)
        if (jobs[k].num >= num) num = jobs[k].num + 1;
    jobs[njobs] = (job_t){ num, lead, last, stopped, ++job_clock, text, SIG_TSTP, 0, 0 };
    return njobs++;
}

// The current job (%+): the one stopped last, or if none is stopped the
// one started or continued last. The previous one (%-) is the same
// among the others.
static int job_current(int skip) {
    int best = -1;
    for (int k = 0; k < njobs; k++) {
        if (k == skip) continue;
        if (best < 0 || jobs[k].stopped > jobs[best].stopped
            || (jobs[k].stopped == jobs[best].stopped && jobs[k].used > jobs[best].used))
            best = k;
    }
    return best;
}

// What a job is doing, as jobs says it: Running, Stopped, or how it
// ended (Done, Done(3) for a failure as POSIX writes it, or the signal).
// How a job that ended went, as bash says it: the signal that ended it,
// or Done, with the status when it is not 0.
static const char* const sig_said[] = {
    [SIG_HUP] = "Hangup", [SIG_INT] = "Interrupt", [3] = "Quit", [4] = "Illegal instruction",
    [6] = "Aborted", [7] = "Bus error", [8] = "Floating point exception", [SIG_KILL] = "Killed",
    [10] = "User defined signal 1", [11] = "Segmentation fault", [12] = "User defined signal 2",
    [14] = "Alarm clock", [SIG_TERM] = "Terminated",
};

static const char* job_state(int k, char* b, size_t size) {
    if (!jobs[k].ended) return jobs[k].stopped ? "Stopped" : "Running";
    int sig = jobs[k].sig, st = jobs[k].status;
    if (sig > 0 && sig < (int)(sizeof sig_said / sizeof *sig_said) && sig_said[sig]) return sig_said[sig];
    if (sig > 0) snprintf(b, size, "Signal %d", sig);
    else if (st) snprintf(b, size, "Done(%d)", st);
    else return "Done";
    return b;
}

static void job_line(int k, int ids, str_t* o) {
    int cur = job_current(-1);
    char mark = k == cur ? '+' : cur >= 0 && k == job_current(cur) ? '-' : ' ';
    char b[48], w[16];
    const char* state = job_state(k, w, sizeof w);
    if (ids) snprintf(b, sizeof b, "[%d]%c %d  %-7s  ", jobs[k].num, mark, jobs[k].lead, state);
    else snprintf(b, sizeof b, "[%d]%c  %-7s  ", jobs[k].num, mark, state);
    sputs(o, b);
    sputs(o, jobs[k].text);
    if (!jobs[k].stopped && !jobs[k].ended) sputs(o, " &");
    sputc(o, '\n');
}

static void say_job(int k) {
    str_t o = { 0, 0, 0 };
    job_line(k, 0, &o);
    shos_write(2, o.s, (size_t)o.n);
    free(o.s);
}

// The command a job runs, for jobs: x's text up to its first line's end,
// or argv's words.
static char* job_text(node_t* x, char** argv) {
    str_t o = { 0, 0, 0 };
    if (x) {
        int len;
        char* t = rebuild(x, &len);
        int n = 0;
        while (n < len && t[n] != '\n') n++;
        while (n && (t[n - 1] == ' ' || t[n - 1] == '\t' || t[n - 1] == '&' || t[n - 1] == ';')) n--;
        int s = 0;
        while (s < n && (t[s] == ' ' || t[s] == '\t')) s++;
        sput(&o, t + s, n - s);
        free(t);
    } else {
        for (int i = 0; argv[i]; i++) {
            if (i) sputc(&o, ' ');
            sputs(&o, argv[i]);
        }
    }
    sputc(&o, 0);
    return o.s;
}

// Waits for job lead, in the foreground, to end or stop. 1: it ended,
// and the caller waits for its tasks (which have ended) and takes the
// terminal back as before. 0: it stopped. The terminal is the shell's
// again, the job is in the table, said so, and *st is 128 + the signal.
// The command line goes on with what follows, as bash's does, except
// that every loop it is in is left (else Ctrl+Z on a loop would only
// stop the program the loop is running, and the loop would start the
// next).
static int fg_wait(int lead, int last, node_t* x, char** argv, int* st) {
    for (;;) {
        int sig = 0, r = shos_job_wait(lead, 0, &sig);
        if (r == SHW_CONTINUED || r == -E_INTR) continue;
        if (r != SHW_STOPPED) return 1;
        shos_tty_fg(0);
        int k = job_of(lead);
        if (k < 0) k = job_add(lead, last, job_text(x, argv), 1);
        jobs[k].stopped = 1;
        jobs[k].sig = sig;
        jobs[k].used = ++job_clock;
        if (sig == SIG_TSTP) shos_write(2, "^Z\n", 3);
        say_job(k);
        S.sig_reported = 1;
        if (!S.ctl && S.loops) {
            S.ctl = CTL_BREAK;
            S.ctln = S.loops;
        }
        *st = 128 + sig;
        return 0;
    }
}

// What job k did since last asked. A stop is said if say; an end is
// marked, with the status of the job's last task.
static void job_poll(int k, int say) {
    int sig, r;
    if (jobs[k].ended) return;
    while ((r = shos_job_wait(jobs[k].lead, SHW_NOHANG, &sig)) > 0 || r == -E_INTR) {
        if (r == SHW_STOPPED) {
            jobs[k].stopped = 1;
            jobs[k].sig = sig;
            jobs[k].used = ++job_clock;
            if (say) say_job(k);
        } else if (r == SHW_CONTINUED) {
            jobs[k].stopped = 0;
        } else if (r == SHW_ENDED) {
            break;
        }
    }
    if (r == 0) return;
    int st;  // it has ended, so this does not wait; nor does it take the status from wait
    while ((st = shos_wait(jobs[k].last, &sig)) == -E_INTR) {}
    jobs[k].ended = 1;
    jobs[k].stopped = 0;
    jobs[k].status = st < 0 ? 0 : st;
    jobs[k].sig = st < 0 ? 0 : sig;  // what ended it, now: no stop is to come
}

// What the jobs did since last asked. JOBS_SAY (at the prompt): a job
// that stopped or ended is said, and one that ended dropped. JOBS_QUIET:
// the same, saying nothing. JOBS_KEEP: an ended job stays, marked, for
// the caller (jobs says it; wait and fg leave it to the prompt).
enum { JOBS_QUIET, JOBS_SAY, JOBS_KEEP };
static void jobs_update(int how) {
    for (int k = 0; k < njobs; k++) job_poll(k, how == JOBS_SAY);
    if (how == JOBS_KEEP) return;
    for (int k = 0; k < njobs;) {
        if (!jobs[k].ended) {
            k++;
            continue;
        }
        if (how == JOBS_SAY) say_job(k);
        job_del(k);
    }
}

void sh_jobs_notify(void) { jobs_update(JOBS_SAY); }

// The job a %spec names (%n, %%, %+, %-, or %text: the one whose command
// starts with text): its index, or -1 having said why.
static int job_spec(const char* who, const char* spec) {
    jobs_update(JOBS_KEEP);
    const char* s = spec[0] == '%' ? spec + 1 : spec;
    int k = -1, cur = job_current(-1);
    int64_t n;
    if (!*s || !strcmp(s, "%") || !strcmp(s, "+")) k = cur;
    else if (!strcmp(s, "-")) k = cur < 0 ? -1 : job_current(cur);
    else if (!parse_int(s, &n)) {
        for (int i = 0; i < njobs; i++)
            if (jobs[i].num == n) k = i;
    } else {
        size_t len = strlen(s);
        for (int i = 0; i < njobs; i++) {
            if (strncmp(jobs[i].text, s, len)) continue;
            if (k >= 0) {
                say("%s: %s: more than one job", who, spec);
                return -1;
            }
            k = i;
        }
    }
    if (k < 0) say("%s: %s: no such job", who, spec);
    return k;
}

int sh_job_lead(const char* who, const char* spec, int* stopped) {
    int k = job_spec(who, spec);
    if (k < 0) return -1;
    *stopped = jobs[k].stopped;
    return jobs[k].lead;
}

// A file that is not a program is read by the shell, as a script: the
// argv that runs argv's file that way (free a->v after).
static void script_argv(argv_t* a, char** argv) {
    static char sh[] = "sh";
    const char* name = argv[0];
    av_add(a, sh);
    char* path = (char*)name;
    if (!strchr(name, '/')) {  // a bare name is a program in the root
        size_t n = strlen(name);
        path = aalloc(n + 2);
        path[0] = '/';
        memcpy(path + 1, name, n);
    }
    av_add(a, path);
    for (int k = 1; argv[k]; k++) av_add(a, argv[k]);
}

// Says why program name could not start (err: -errno), on fd 2 or the
// shell's own; the status for it, 127 or 126.
static int prog_failed(const char* name, int err, int fd2, int explicit_run) {
    int keep = say_fd, st;
    if (fd2 >= 0) say_fd = fd2;
    int bare = !strchr(name, '/') && !strchr(name, '.');
    if ((err == -E_NOENT || err == -E_INVAL) && bare) {
        if (S.ui && !explicit_run) say("Unknown command '%s'; try 'help'", name);
        else say("%s: not found", name);
        st = 127;
    } else {
        say("%s: %s", name, shos_strerror(name, -err));
        st = err == -E_NOENT ? 127 : 126;
    }
    say_fd = keep;
    return st;
}

// Whether entries a and b ("NAME=value", or a bare NAME) name the same.
static int same_name(const char* a, const char* b) {
    while (*a && *a != '=' && *a == *b) a++, b++;
    return (!*a || *a == '=') && (!*b || *b == '=');
}

// The environment a program starts with: the exported variables, and
// extra ("NAME=value", from x=1 prog) in place of any of the same name,
// the last of a name winning. In the arena, ending with 0.
static char** prog_env(char** extra, int n) {
    int count = n;
    for (int h = 0; h < NBUCKETS; h++)
        for (var_t* v = vars[h]; v; v = v->next) count += v->exported;
    char** env = aalloc((size_t)(count + 1) * sizeof *env);
    int k = 0;
    for (int h = 0; h < NBUCKETS; h++) {
        for (var_t* v = vars[h]; v; v = v->next) {
            if (!v->exported || !v->val) continue;
            int i = 0;
            while (i < n && !same_name(extra[i], v->name)) i++;
            if (i < n) continue;
            size_t a = strlen(v->name), b = strlen(v->val);
            char* e = aalloc(a + b + 2);
            memcpy(e, v->name, a);
            e[a] = '=';
            memcpy(e + a + 1, v->val, b);
            env[k++] = e;
        }
    }
    for (int i = 0; i < n; i++) {
        int j = i + 1;
        while (j < n && !same_name(extra[i], extra[j])) j++;
        if (j == n) env[k++] = extra[i];
    }
    return env;
}

// The assignments before the builtin running now (x=1 exec prog): set
// already, so what they set is in the variables.
static word_t* builtin_assigns;

// The environment for a program a builtin starts: the exported
// variables and that builtin's assignments.
static char** builtin_env(void) {
    argv_t ex = { 0, 0, 0 };
    for (word_t* w = builtin_assigns; w; w = w->next) {
        int eq = 0;
        while (w->p[eq] != '=') eq++;
        var_t* v = vfind(w->p, eq);
        if (!v || !v->val) continue;
        size_t b = strlen(v->val);
        char* e = aalloc((size_t)eq + b + 2);
        memcpy(e, w->p, (size_t)eq);
        e[eq] = '=';
        memcpy(e + eq + 1, v->val, b);
        av_add(&ex, e);
    }
    char** env = prog_env(ex.v, ex.n);
    free(ex.v);
    return env;
}

// Starts a program with environment env: its task id, or -1 having said
// why (*st: the status).
static int spawn_prog(char** argv, char** env, const int fds[3], int fd3, int how, int lead, int* st, int explicit_run) {
    int id = shos_spawn(argv[0], argv, env, fds, fd3, how, lead);
    if (id == -E_NOEXEC) {
        argv_t a = { 0, 0, 0 };
        script_argv(&a, argv);
        id = shos_spawn(SHOS_SELF, a.v, env, fds, fd3, how, lead);
        free(a.v);
    }
    if (id >= 0) return id;
    *st = prog_failed(argv[0], id, fds[2], explicit_run);
    return -1;
}

// Starts a copy of the shell (a subshell) with fds as its 0, 1 and 2: 0
// in the copy, its task id here, or -1 (said). The copy starts as a shell
// apart would: not the prompt's, with no jobs or loops of its own and
// nothing being collected; it runs its part and ends with shos_exit.
static int fork_shell(const int fds[3], int how, int lead) {
    int id = shos_fork(fds, how, lead);
    if (id < 0) {
        say("fork: %s", shos_strerror("fork", -id));
        return -1;
    }
    if (id) return id;
    S.interactive = 0;
    S.loops = 0;
    S.cap = 0;
    S.slots = 0;  // fds 3 and up are shut
    S.nbg = 0;
    S.did_subst = 0;
    in_stage = 0;
    while (njobs) job_del(njobs - 1);
    traps_forget();
    return 0;
}

static int finish(void);

// Runs x in a subshell: its task id, or -1 (said).
static int fork_node(node_t* x, const int fds[3], int how, int lead) {
    int id = fork_shell(fds, how, lead);
    if (id) return id;
    run(x);
    shos_exit(finish());
}

// x runs a program that can be started as it is: its first word is typed
// plainly and is not a function or one of the shell's commands.
// 1: x runs a program. 2: it is `run PROG ...`, which starts PROG the
// same way, so that a job in the background or a pipeline's stage is
// the program itself (what tasks shows, and kill and Ctrl+C reach)
// rather than a shell waiting for it. 0: anything else.
static int prog_cmd(node_t* x) {
    if (x->kind != N_SIMPLE || !x->words || x->assigns) return 0;
    word_t* w = x->words;
    if (!plain(w->p, w->n)) return 0;
    amark_t m = amark();
    char* name = adup(w->p, w->n);
    int r = ffind(name) ? 0 : core_find(name) ? (!strcmp(name, "run") && w->next ? 2 : 0) : !ext_find(name);
    arelease(m);
    return r;
}

// Starts x apart from the shell, with fds as its 0, 1 and 2: a program as
// it is, anything else in a shell of its own. The task id, or -1 (said;
// *st: the status).
static int spawn_apart(node_t* x, const int fds_in[3], int how, int lead, int* st) {
    *st = 2;
    int kind = prog_cmd(x);
    if (kind) {
        amark_t m = amark();
        argv_t av = { 0, 0, 0 };
        int id = -1, skip = kind - 1;  // past `run`
        if (expand_words(x->words, &av) == 0 && av.n > skip) {
            int fds[3] = { fds_in[0], fds_in[1], fds_in[2] }, fd3 = -1, opened[MAX_OPEN], nopen = 0;
            *st = 1;
            if (prog_fds(x->redirs, fds, &fd3, opened, &nopen) == 0) {
                if (S.opt_x) trace(av.v, av.n);
                id = spawn_prog(av.v + skip, prog_env(0, 0), fds, fd3, how, lead, st, skip);
                close_all(opened, nopen);
            }
        } else if (skip && !S.ctl && av.n == 1) {
            say("run: needs a program");
        }
        free(av.v);
        arelease(m);
        return id;
    }
    return fork_node(x, fds_in, how, lead);
}

// A program, with its own assignments (x=1 prog) in its environment
// rather than the shell's variables.
static int run_prog(node_t* x, argv_t* av) {
    argv_t ex = { 0, 0, 0 };
    for (word_t* w = x->assigns; w; w = w->next) {
        int eq = 0, len;
        while (w->p[eq] != '=') eq++;
        char* v = expand_str(w->p + eq + 1, w->n - eq - 1, C_ASSIGN, &len);
        if (!S.ctl && is_ro(w->p, eq)) {
            ro_error(w->p, eq);
            sh_abort(2);
        }
        if (S.ctl) {
            free(ex.v);
            return 1;
        }
        char* e = aalloc((size_t)eq + (size_t)len + 2);
        memcpy(e, w->p, (size_t)eq + 1);
        memcpy(e + eq + 1, v, (size_t)len);
        av_add(&ex, e);
    }
    char** env = prog_env(ex.v, ex.n);
    free(ex.v);
    int fds[3] = { 0, 1, 2 }, fd3 = -1, opened[MAX_OPEN], nopen = 0, st;
    if (prog_fds(x->redirs, fds, &fd3, opened, &nopen) < 0) return 1;
    int how = S.interactive ? SHJ_NEW_FG : SHJ_SAME;
    int id = spawn_prog(av->v, env, fds, fd3, how, 0, &st, 0);
    close_all(opened, nopen);
    if (id < 0) return st;
    if (how == SHJ_NEW_FG && !fg_wait(id, id, x, 0, &st)) return st;
    st = wait_task(id, 1, 0);
    if (how == SHJ_NEW_FG) shos_job_done(id);
    return st;
}

// A program run as asked (run, exec), with the shell's 0, 1 and 2.
static int run_argv(char** argv) {
    int fds[3] = { 0, 1, 2 }, st;
    int how = S.interactive ? SHJ_NEW_FG : SHJ_SAME;
    int id = spawn_prog(argv, builtin_env(), fds, -1, how, 0, &st, 1);
    if (id < 0) return st;
    if (how == SHJ_NEW_FG && !fg_wait(id, id, 0, argv, &st)) return st;
    st = wait_task(id, 1, 0);
    if (how == SHJ_NEW_FG) shos_job_done(id);
    return st;
}

// ---- $( ) ----

static void read_all(int fd, str_t* out) {
    char buf[512];
    for (;;) {
        int r = shos_read(fd, buf, sizeof buf);
        if (r == -E_INTR) continue;
        if (r <= 0) break;
        sput(out, buf, r);
    }
}

// Runs text and collects what it writes. A command of the shell's own
// that only writes runs inside it, a program is started as it is, and
// anything else runs in a shell of its own.
static void run_capture(const char* text, int n, str_t* out) {
    amark_t m = amark();
    src_t src = { text, n, 0, 0, 0, 0, 0 };
    src.hdtail = &src.hdocs;
    lex_t L;
    lx_init(&L, &src, 1);
    L.noalias = 1;  // read only to look for a quicker way: run_text puts them in
    node_t* x = p_clist(&L, 1);
    if (x && tok(&L) != T_EOF) near(&L);
    S.did_subst = 1;
    if (L.err) {
        say("%s", L.emsg);
        sh_abort(2);
        S.subst_status = 2;
        arelease(m);
        return;
    }
    node_t* c = x->kids;
    if (!c) {
        S.subst_status = 0;
        arelease(m);
        return;
    }
    int st = 2, id = -1, p[2] = { -1, -1 };
    if (!c->next && !c->bg && c->kind == N_SIMPLE && !c->assigns && !c->redirs && c->words &&
        plain(c->words->p, c->words->n) && !alias_find(c->words->p, c->words->n)) {
        char* name = adup(c->words->p, c->words->n);
        const sh_builtin_t* b = ffind(name) ? 0 : core_find(name);
        if (b && (b->flags & SHB_PURE)) {
            argv_t av = { 0, 0, 0 };
            if (expand_words(c->words, &av) == 0) {
                str_t* oc = S.cap;
                S.cap = out;
                if (S.opt_x) trace(av.v, av.n);
                st = b->fn(av.n, av.v);
                S.cap = oc;
            }
            free(av.v);
            S.subst_status = st;
            S.did_subst = 1;
            arelease(m);
            return;
        }
        if (!b && !ffind(name) && !ext_find(name)) {
            argv_t av = { 0, 0, 0 };
            if (expand_words(c->words, &av) == 0) {
                int e = shos_pipe(p);
                if (e < 0) {
                    say("pipe: %s", shos_strerror("pipe", -e));
                } else {
                    int fds[3] = { 0, p[1], 2 };
                    if (S.opt_x) trace(av.v, av.n);
                    id = spawn_prog(av.v, prog_env(0, 0), fds, -1, SHJ_SAME, 0, &st, 0);
                }
            }
            free(av.v);
            goto collect;
        }
    }
    {
        int e = shos_pipe(p);
        if (e < 0) {
            say("pipe: %s", shos_strerror("pipe", -e));
        } else {
            int fds[3] = { 0, p[1], 2 };
            id = fork_shell(fds, SHJ_SAME, 0);
            if (id == 0) {
                run_text(text, n, 1, 0, 0);
                shos_exit(finish());
            }
        }
    }
collect:
    if (p[1] >= 0) shos_close(p[1]);
    if (p[0] >= 0) {
        read_all(p[0], out);
        shos_close(p[0]);
    }
    if (id >= 0) st = wait_task(id, 0, 0);
    S.subst_status = st;
    S.did_subst = 1;
    arelease(m);
}

// ---- Commands inside the shell ----

static int assign_word(word_t* w, save_t** save, str_t* tr) {
    int eq = 0;
    while (w->p[eq] != '=') eq++;
    int len;
    char* v = expand_str(w->p + eq + 1, w->n - eq - 1, C_ASSIGN, &len);
    if (S.ctl) return -1;
    if (save) save_var(save, w->p, eq);
    if (vsetn(w->p, eq, v) < 0) {
        sh_abort(2);
        return -1;
    }
    if (tr) {
        sputc(tr, ' ');
        sput(tr, w->p, eq + 1);
        if (needs_quote(v)) put_quoted(tr, v);
        else sputs(tr, v);
    }
    return 0;
}

static int run_builtin(const sh_builtin_t* b, node_t* x, argv_t* av) {
    int special = b->flags & 0x100;
    save_t* saved = 0;
    for (word_t* w = x->assigns; w; w = w->next) {
        if (assign_word(w, special ? 0 : &saved, 0) < 0) {
            restore_vars(saved);
            return 1;
        }
    }
    rsaves_t sv;
    sv.n = 0;
    if (apply_redirs(x->redirs, &sv) < 0) {
        restore_vars(saved);
        if (special) sh_abort(2);
        return 1;
    }
    int st;
    if (b->fn == b_exec && av->n == 1) {
        keep_redirs(&sv);
        st = 0;
    } else {
        int wf = S.wfail;
        word_t* ba = builtin_assigns;
        S.wfail = 0;
        builtin_assigns = x->assigns;
        st = b->fn(av->n, av->v);
        builtin_assigns = ba;
        if (S.wfail && !st) st = 1;
        S.wfail = wf;
        restore_redirs(&sv);
    }
    restore_vars(saved);
    return st;
}

static void free_params(void) {
    for (int i = 0; i < S.pc; i++) free(S.pv[i]);
    free(S.pv);
    S.pv = 0;
    S.pc = 0;
}

static int call_func(func_t* f, node_t* x, argv_t* av) {
    if (S.fdepth >= MAX_CALLS) {
        say("%s: functions call each other too deeply", f->name);
        sh_abort(2);
        return 2;
    }
    save_t* frame = 0;
    for (word_t* w = x->assigns; w; w = w->next) {  // (exported while it runs)
        if (assign_word(w, &frame, 0) < 0) {
            restore_vars(frame);
            return 1;
        }
        int eq = 0;
        while (w->p[eq] != '=') eq++;
        vfind(w->p, eq)->exported = 1;
    }
    rsaves_t sv;
    sv.n = 0;
    if (apply_redirs(x->redirs, &sv) < 0) {
        restore_vars(frame);
        return 1;
    }
    char** opv = S.pv;
    int opc = S.pc;
    S.pv = 0;
    S.pc = 0;
    set_params(av->v + 1, av->n - 1);
    save_t** oframe = S.frame;
    S.frame = &frame;
    S.fdepth++;
    char* body = adup(f->body, f->len);  // the function may be changed while it runs
    S.last = 0;
    text_read = 1;  // its aliases were put in when it was defined
    run_text(body, f->len, 1, 0, 0);
    int st = S.last;
    S.fdepth--;
    if (S.ctl == CTL_RETURN) {
        S.ctl = CTL_NONE;
        st = S.retval;
    }
    free_params();
    S.pv = opv;
    S.pc = opc;
    S.frame = oframe;
    restore_redirs(&sv);
    restore_vars(frame);
    return st;
}

static int run_simple(node_t* x) {
    amark_t m = amark();
    argv_t av = { 0, 0, 0 };
    int st = 0;
    S.did_subst = 0;
    S.subst_status = 0;
    if (expand_words(x->words, &av) < 0) goto done;
    if (av.n == 0) {
        str_t tr = { 0, 0, 0 };
        sputc(&tr, '+');
        for (word_t* w = x->assigns; w; w = w->next)
            if (assign_word(w, 0, S.opt_x ? &tr : 0) < 0) break;
        if (S.opt_x && x->assigns && !S.ctl) {
            sputc(&tr, '\n');
            bout(2, tr.s, tr.n);
        }
        free(tr.s);
        if (S.ctl) goto done;
        st = S.did_subst ? S.subst_status : 0;
        if (x->redirs) {
            rsaves_t sv;
            sv.n = 0;
            if (apply_redirs(x->redirs, &sv) < 0) st = 1;
            else restore_redirs(&sv);
        }
        goto done;
    }
    if (S.opt_x) trace(av.v, av.n);
    const char* name = av.v[0];
    func_t* f = ffind(name);
    const sh_builtin_t* b;
    if (f) st = call_func(f, x, &av);
    else if ((b = core_find(name)) || (b = ext_find(name))) st = run_builtin(b, x, &av);
    else st = run_prog(x, &av);
done:
    if (S.ctl == CTL_ABORT && st == 0) st = S.abort_status;
    free(av.v);
    arelease(m);
    return st;
}

// ---- Pipelines, lists, compound commands ----

// x can run inside the shell as the first command of a pipeline: one of
// its commands that only writes. Not with job control (at the prompt):
// there the shell is no part of the pipeline's job, so Ctrl+Z would not
// stop it, and it could block writing to a stopped reader.
static int pure_stage(node_t* x) {
    if (x->kind != N_SIMPLE || !x->words || x->assigns || x->redirs) return 0;
    word_t* w = x->words;
    if (!plain(w->p, w->n)) return 0;
    amark_t m = amark();
    char* name = adup(w->p, w->n);
    const sh_builtin_t* b = ffind(name) ? 0 : core_find(name);
    if (!b && !ffind(name)) b = ext_find(name);
    arelease(m);
    return b && (b->flags & SHB_PURE);
}

static int run_stages(node_t* x) {
    int ids[MAX_STAGES], n = 0, k = 0, lead = 0, prev = -1, st = 0, def_fd = -1;
    node_t* def = 0;
    for (node_t* c = x->kids; c; c = c->next) n++;
    if (n > MAX_STAGES) {
        say("a pipeline can have at most %d commands", MAX_STAGES);
        return 2;
    }
    int fg = S.interactive;
    for (node_t* c = x->kids; c; c = c->next, k++) {
        int p[2] = { -1, -1 };
        ids[k] = -1;
        if (c->next) {
            int e = shos_pipe(p);
            if (e < 0) {
                say("pipe: %s", shos_strerror("pipe", -e));
                st = 2;
                for (int j = k; j < n; j++) ids[j] = -1;
                break;
            }
        }
        if (k == 0 && c->next && !fg && pure_stage(c)) {
            def = c;  // it runs once the rest have started, to have a reader
            def_fd = p[1];
        } else {
            int fds[3] = { prev >= 0 ? prev : 0, c->next ? p[1] : 1, 2 };
            int how = lead ? (fg ? SHJ_JOIN : SHJ_SAME) : (fg ? SHJ_NEW_FG : SHJ_SAME);
            int sst;
            ids[k] = spawn_apart(c, fds, how, lead, &sst);
            if (ids[k] < 0 && !c->next) st = sst;
            if (ids[k] >= 0 && !lead) lead = ids[k];
            if (p[1] >= 0) shos_close(p[1]);
        }
        if (prev >= 0) shos_close(prev);
        prev = p[0];
        if (S.ctl) {
            for (int j = k + 1; j < n; j++) ids[j] = -1;
            break;
        }
    }
    if (prev >= 0) shos_close(prev);
    if (def) {
        if (!S.ctl) {
            rsaves_t sv;
            sv.n = 0;
            if (save_fd(&sv, 1, def_fd) == 0) {
                shos_dup2(def_fd, 1);
                in_stage++;
                run(def);
                in_stage--;
                restore_redirs(&sv);
            }
        }
        shos_close(def_fd);
    }
    if (fg && lead && !fg_wait(lead, ids[n - 1] >= 0 ? ids[n - 1] : lead, x, 0, &st)) return st;
    for (k = 0; k < n; k++) {
        if (ids[k] < 0) continue;
        int s = wait_task(ids[k], k == n - 1 ? 1 : 2, 0);
        if (k == n - 1) st = s;
    }
    if (fg && lead) shos_job_done(lead);
    return st;
}

static int pipe_status(node_t* x) {  // N_PIPE
    if (x->bang) S.noerrexit++;
    int st = x->kids->next ? run_stages(x) : run(x->kids);
    if (x->bang) {
        S.noerrexit--;
        st = !st;
    }
    return st;
}

// A pipeline as an item of a list, or the last of && and ||: set -e
// looks at it.
static int run_pl(node_t* x) {
    int st = x->kind == N_PIPE ? pipe_status(x) : run(x);
    S.last = st;
    if (st && S.opt_e && !S.noerrexit && !S.ctl && !(x->kind == N_PIPE && x->bang)) {
        S.ctl = CTL_EXIT;
        S.exit_status = st;
    }
    return st;
}

static int run_andor(node_t* x) {
    node_t* a = x->a;
    S.noerrexit++;
    int st = a->kind == N_AND || a->kind == N_OR ? run_andor(a) : run_pl(a);
    S.noerrexit--;
    S.last = st;
    if (S.ctl) return st;
    if ((x->kind == N_AND) == (st == 0)) st = run_pl(x->b);
    return st;
}

// Task id runs in the background now: it is $!, and wait waits for it.
static void bg_remember(int id) {
    S.bg = id;
    if (S.nbg == MAX_BG) {
        memmove(S.bgids, S.bgids + 1, (MAX_BG - 1) * sizeof *S.bgids);
        S.nbg--;
    }
    S.bgids[S.nbg++] = id;
}

static int run_bg(node_t* c) {
    int fds[3] = { 0, 1, 2 }, st;
    int how = S.interactive ? SHJ_NEW_BG : SHJ_SAME;
    int id = spawn_apart(c, fds, how, 0, &st);
    if (id < 0) return S.ctl ? st : 0;
    bg_remember(id);
    if (S.interactive) {
        int k = job_add(id, id, job_text(c, 0), 0);
        char b[64];
        snprintf(b, sizeof b, "[%d] task %d started in the background\n", jobs[k].num, id);
        shos_write(2, b, strlen(b));
    }
    return 0;
}

static int run_list(node_t* x) {
    int st = 0;
    for (node_t* c = x->kids; c && !stop(); c = c->next) {
        if (c->bg) st = run_bg(c);
        else if (c->kind == N_AND || c->kind == N_OR) st = run_andor(c);
        else st = run_pl(c);
        S.last = st;
    }
    return st;
}

// After a part of a loop ran: 1 to leave the loop.
static int loop_ctl(void) {
    if (S.ctl == CTL_BREAK) {
        if (--S.ctln <= 0) S.ctl = CTL_NONE;
        return 1;
    }
    if (S.ctl == CTL_CONTINUE) {
        if (--S.ctln > 0) return 1;
        S.ctl = CTL_NONE;
        return 0;
    }
    return S.ctl != CTL_NONE;
}

static int run_while(node_t* x) {
    int st = 0;
    S.loops++;
    for (;;) {
        S.noerrexit++;
        int c = run(x->a);
        S.noerrexit--;
        if (S.ctl) {
            if (loop_ctl()) break;
            continue;
        }
        if ((c == 0) != (x->kind == N_WHILE)) break;
        st = run(x->b);
        if (S.ctl && loop_ctl()) break;
        if (stop()) break;
    }
    S.loops--;
    return st;
}

static int run_for(node_t* x) {
    amark_t m = amark();
    argv_t av = { 0, 0, 0 };
    int st = 0;
    if (!x->has_in) {
        for (int k = 0; k < S.pc; k++) av_add(&av, adup(S.pv[k], (int)strlen(S.pv[k])));
    } else if (expand_words(x->words, &av) < 0) {
        free(av.v);
        arelease(m);
        return 1;
    }
    S.loops++;
    for (int i = 0; i < av.n; i++) {
        if (vsetn(x->name, x->nlen, av.v[i]) < 0) {
            sh_abort(2);
            st = 2;
            break;
        }
        st = run(x->b);
        if (S.ctl && loop_ctl()) break;
        if (stop()) break;
    }
    S.loops--;
    free(av.v);
    arelease(m);
    return st;
}

static int run_case(node_t* x) {
    amark_t m = amark();
    int sn;
    char* subj = expand_str(x->words->p, x->words->n, C_TILDE, &sn);
    if (S.ctl) {
        arelease(m);
        return 1;
    }
    for (citem_t* it = x->items; it; it = it->next) {
        for (word_t* p = it->pats; p; p = p->next) {
            char* pc;
            unsigned char* pl;
            int pn;
            ex_pattern(p->p, p->n, &pc, &pl, &pn);
            if (S.ctl) {
                arelease(m);
                return 1;
            }
            if (pmatch(pc, pl, pn, subj, sn, 0)) {
                arelease(m);
                return it->body ? run(it->body) : 0;
            }
        }
    }
    arelease(m);
    return 0;
}

static int run_subshell(node_t* x) {
    amark_t m = amark();
    int fds[3] = { 0, 1, 2 }, fd3 = -1, opened[MAX_OPEN], nopen = 0;
    int r = prog_fds(x->redirs, fds, &fd3, opened, &nopen);
    arelease(m);
    if (r < 0) return 1;
    int how = S.interactive ? SHJ_NEW_FG : SHJ_SAME;
    int id = fork_node(x->a, fds, how, 0);
    close_all(opened, nopen);
    if (id < 0) return 2;
    int st;
    if (how == SHJ_NEW_FG && !fg_wait(id, id, x, 0, &st)) return st;
    st = wait_task(id, 1, 0);
    if (how == SHJ_NEW_FG) shos_job_done(id);
    return st;
}

static int run_node(node_t* x) {
    switch (x->kind) {
    case N_LIST: return run_list(x);
    case N_AND:
    case N_OR: return run_andor(x);
    case N_PIPE: return pipe_status(x);
    case N_SIMPLE: return run_simple(x);
    case N_IF: {
        S.noerrexit++;
        int c = run(x->a);
        S.noerrexit--;
        if (S.ctl) return c;
        if (c == 0) return run(x->b);
        return x->c ? run(x->c) : 0;
    }
    case N_WHILE:
    case N_UNTIL: return run_while(x);
    case N_FOR: return run_for(x);
    case N_CASE: return run_case(x);
    case N_BRACE: return run(x->a);
    case N_SUBSHELL: return run_subshell(x);
    case N_FUNC: {
        int len;
        char* body = rebuild(x->a, &len);
        fdefine(x->name, x->nlen, body, len);
        return 0;
    }
    }
    return 0;
}

static int run(node_t* x) {
    if (stop()) return S.last;
    int st;
    if (x->redirs && x->kind != N_SIMPLE && x->kind != N_SUBSHELL) {
        rsaves_t sv;
        sv.n = 0;
        if (apply_redirs(x->redirs, &sv) < 0) {
            S.last = 1;
            return 1;
        }
        st = run_node(x);
        restore_redirs(&sv);
    } else {
        st = run_node(x);
    }
    S.last = st;
    if (sh_trap_any) run_traps();
    return st;
}

// Runs the commands in text, one complete command at a time. eof_ok: the
// text is all there is; if not, P_MORE says the last command is not
// finished, and *more_at where it starts. top: at the prompt.
static int run_text(const char* text, int n, int eof_ok, int* more_at, int top) {
    src_t src = { text, n, 0, 0, 0, 0, 0 };
    src.hdtail = &src.hdocs;
    lex_t L;
    lx_init(&L, &src, eof_ok);
    L.noalias = text_read;
    text_read = 0;
    int r = P_OK, ostart = 0;
    while (!stop()) {
        if (src.own && L.i >= src.tail_at) {  // past what aliases made: back to the text itself
            int o = L.i - src.tail_at + src.tail_orig;
            src_release(&src);
            for (int k = 0; k < L.nastk; k++) L.astk[k].end += o - L.i;
            if (L.anext) L.anext += o - L.i;
            src.base = L.s = text;
            src.len = L.n = n;
            src.tail_at = src.tail_orig = 0;
            L.pe += o - L.i;
            L.i = o;
            L.have = 0;
        }
        amark_t m = amark();
        int start = L.i;
        if (start >= src.tail_at) ostart = start - src.tail_at + src.tail_orig;
        node_t* x = p_complete(&L);
        if (L.err) {
            if (L.err == P_MORE) {
                if (more_at) *more_at = ostart;
                r = P_MORE;
            } else {
                say("%s", L.emsg);
                S.last = 2;
                sh_abort(2);
                r = P_BAD;
            }
            arelease(m);
            break;
        }
        if (!x) {
            arelease(m);
            break;
        }
        if (top) S.sig_reported = 0;
        run(x);
        if (top && S.interactive && S.last && !S.sig_reported && S.ctl != CTL_EXIT && S.front && S.front->report_status)
            S.front->report_status(S.last);
        arelease(m);
        src.hdocs = 0;
        src.hdtail = &src.hdocs;
    }
    src_release(&src);
    return r;
}

// ---- The shell's own commands ----

#define SHB_SPECIAL 0x100  // assignments before it stay; its errors stop a script

static int b_true(int argc, char** argv) { (void)argc; (void)argv; return 0; }
static int b_false(int argc, char** argv) { (void)argc; (void)argv; return 1; }

static int hexval(int c) {
    if (is_digit(c)) return c - '0';
    c = fold_c(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// echo -e's escapes. 1 if \c asked to stop.
static int echo_esc(str_t* o, const char* s) {
    for (; *s; s++) {
        if (*s != '\\' || !s[1]) {
            sputc(o, *s);
            continue;
        }
        s++;
        switch (*s) {
        case 'n': sputc(o, '\n'); break;
        case 't': sputc(o, '\t'); break;
        case 'r': sputc(o, '\r'); break;
        case 'a': sputc(o, '\a'); break;
        case 'b': sputc(o, '\b'); break;
        case 'e': sputc(o, 27); break;
        case 'f': sputc(o, '\f'); break;
        case 'v': sputc(o, '\v'); break;
        case '\\': sputc(o, '\\'); break;
        case 'c': return 1;
        case '0': {
            int v = 0, n = 0;
            while (n < 3 && s[1] >= '0' && s[1] <= '7') v = v * 8 + (*++s - '0'), n++;
            sputc(o, (char)v);
            break;
        }
        case 'x': {
            int v = 0, n = 0;
            while (n < 2 && hexval((unsigned char)s[1]) >= 0) v = v * 16 + hexval((unsigned char)*++s), n++;
            if (n) sputc(o, (char)v);
            else sputs(o, "\\x");
            break;
        }
        default:
            sputc(o, '\\');
            sputc(o, *s);
            break;
        }
    }
    return 0;
}

static int b_echo(int argc, char** argv) {
    int a = 1, nl = 1, esc = 0;
    for (; a < argc; a++) {
        const char* s = argv[a];
        if (s[0] != '-' || !s[1]) break;
        int ok = 1;
        for (int i = 1; s[i]; i++)
            if (s[i] != 'n' && s[i] != 'e' && s[i] != 'E') ok = 0;
        if (!ok) break;
        for (int i = 1; s[i]; i++) {
            if (s[i] == 'n') nl = 0;
            else esc = s[i] == 'e';
        }
    }
    str_t o = { 0, 0, 0 };
    sput(&o, "", 0);
    int stopped = 0;
    for (int first = a; a < argc && !stopped; a++) {
        if (a > first) sputc(&o, ' ');
        if (esc) stopped = echo_esc(&o, argv[a]);
        else sputs(&o, argv[a]);
    }
    if (nl && !stopped) sputc(&o, '\n');
    bout(1, o.s, o.n);
    free(o.s);
    return 0;
}

static void pf_out(void* ctx, const char* s, uint32_t n) { sput(ctx, s, (int)n); }

static void pf_err(void* ctx, const char* s, uint32_t n) {
    str_t* o = ctx;
    if (o->n) {
        bout(1, o->s, o->n);
        o->n = 0;
    }
    bout(2, s, (int)n);
}

static int b_printf(int argc, char** argv) {
    if (argc < 2) {
        say("printf: missing operand");
        return 1;
    }
    if (!strcmp(argv[1], "--")) {
        argv++;
        if (--argc < 2) return 0;
    }
    str_t o = { 0, 0, 0 };
    pf_io_t io = { pf_out, pf_err, &o };
    int st = pf_run(&io, argv[1], argc - 2, argv + 2);
    if (o.n) bout(1, o.s, o.n);
    free(o.s);
    return st;
}

static int b_pwd(int argc, char** argv) {
    (void)argc;
    (void)argv;
    char b[PBUF + 1];
    int r = shos_getcwd(b, PBUF);
    if (r < 0) {
        say("pwd: %s", shos_strerror(".", -r));
        return 1;
    }
    size_t n = strlen(b);
    b[n] = '\n';
    bout(1, b, (int)n + 1);
    return 0;
}

// test and [

static char** t_v;
static int t_n, t_i, t_bad;

static int t_isunary(const char* s) { return s[0] == '-' && s[1] && !s[2] && strchr("efdsrwxnzhLtbcpS", s[1]); }

static int t_isbinary(const char* s) {
    static const char* const ops[] = { "=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt", "-ge" };
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++)
        if (strcmp(s, ops[i]) == 0) return 1;
    return 0;
}

static int t_num(const char* s, int64_t* v) {
    const char* p = s;
    while (*p == ' ' || *p == '\t') p++;
    int n = (int)strlen(p);
    while (n && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
    char buf[32];
    if (n > 0 && n < (int)sizeof buf) {
        memcpy(buf, p, (size_t)n);
        buf[n] = 0;
        if (parse_int(buf, v) == 0) return 1;
    }
    if (!t_bad) say("test: %s: integer expected", s);
    t_bad = 1;
    return 0;
}

static int t_unary(char op, const char* a) {
    long size = 0;
    switch (op) {
    case 'n': return a[0] != 0;
    case 'z': return a[0] == 0;
    case 'e':
    case 'r':
    case 'w':
    case 'x': return shos_stat(a, &size) != SHS_NONE;
    case 'f': return shos_stat(a, &size) == SHS_FILE;
    case 'd': return shos_stat(a, &size) == SHS_DIR;
    case 's': return shos_stat(a, &size) != SHS_NONE && size > 0;
    case 't': {
        int64_t fd;
        return t_num(a, &fd) && fd >= 0 && fd < 1024 && shos_isatty((int)fd);
    }
    }
    return 0;  // no links, devices, pipes or sockets have names here
}

static int t_binary(const char* a, const char* op, const char* b) {
    if (!strcmp(op, "=") || !strcmp(op, "==")) return strcmp(a, b) == 0;
    if (!strcmp(op, "!=")) return strcmp(a, b) != 0;
    if (!strcmp(op, "<")) return strcmp(a, b) < 0;
    if (!strcmp(op, ">")) return strcmp(a, b) > 0;
    int64_t x, y;
    if (!t_num(a, &x) || !t_num(b, &y)) return 0;
    switch (op[1] * 256 + op[2]) {
    case 'e' * 256 + 'q': return x == y;
    case 'n' * 256 + 'e': return x != y;
    case 'l' * 256 + 't': return x < y;
    case 'l' * 256 + 'e': return x <= y;
    case 'g' * 256 + 't': return x > y;
    case 'g' * 256 + 'e': return x >= y;
    }
    return 0;
}

static int t_or(void);

static int t_primary(void) {
    if (t_i >= t_n) {
        if (!t_bad) say("test: argument expected");
        t_bad = 1;
        return 0;
    }
    const char* s = t_v[t_i];
    if (!strcmp(s, "!")) {
        t_i++;
        return !t_primary();
    }
    if (!strcmp(s, "(") && t_i + 1 < t_n) {
        t_i++;
        int r = t_or();
        if (t_i >= t_n || strcmp(t_v[t_i], ")")) {
            if (!t_bad) say("test: ')' expected");
            t_bad = 1;
            return 0;
        }
        t_i++;
        return r;
    }
    if (t_i + 2 < t_n && t_isbinary(t_v[t_i + 1])) {
        int r = t_binary(s, t_v[t_i + 1], t_v[t_i + 2]);
        t_i += 3;
        return r;
    }
    if (t_isunary(s) && t_i + 1 < t_n) {
        int r = t_unary(s[1], t_v[t_i + 1]);
        t_i += 2;
        return r;
    }
    t_i++;
    return s[0] != 0;
}

static int t_and(void) {
    int r = t_primary();
    while (!t_bad && t_i < t_n && !strcmp(t_v[t_i], "-a")) {
        t_i++;
        int r2 = t_primary();
        r = r && r2;
    }
    return r;
}

static int t_or(void) {
    int r = t_and();
    while (!t_bad && t_i < t_n && !strcmp(t_v[t_i], "-o")) {
        t_i++;
        int r2 = t_and();
        r = r || r2;
    }
    return r;
}

static int t_not(int st) { return st == 2 ? 2 : !st; }

// The exit status for the test v[0..n), by POSIX's rules for up to four
// arguments, and the grammar beyond.
static int t_eval(int n, char** v) {
    int r;
    t_bad = 0;
    switch (n) {
    case 0: return 1;
    case 1: return v[0][0] ? 0 : 1;
    case 2:
        if (!strcmp(v[0], "!")) return v[1][0] ? 1 : 0;
        if (t_isunary(v[0])) {
            r = t_unary(v[0][1], v[1]);
            return t_bad ? 2 : !r;
        }
        say("test: %s: unary operator expected", v[0]);
        return 2;
    case 3:
        if (t_isbinary(v[1])) {
            r = t_binary(v[0], v[1], v[2]);
            return t_bad ? 2 : !r;
        }
        if (!strcmp(v[1], "-a")) return !(v[0][0] && v[2][0]);
        if (!strcmp(v[1], "-o")) return !(v[0][0] || v[2][0]);
        if (!strcmp(v[0], "!")) return t_not(t_eval(2, v + 1));
        if (!strcmp(v[0], "(") && !strcmp(v[2], ")")) return t_eval(1, v + 1);
        break;
    case 4:
        if (!strcmp(v[0], "!")) return t_not(t_eval(3, v + 1));
        if (!strcmp(v[0], "(") && !strcmp(v[3], ")")) return t_eval(2, v + 1);
        break;
    }
    t_v = v;
    t_n = n;
    t_i = 0;
    t_bad = 0;
    r = t_or();
    if (!t_bad && t_i < t_n) {
        say("test: %s: unexpected operator", t_v[t_i]);
        return 2;
    }
    return t_bad ? 2 : !r;
}

static int b_test(int argc, char** argv) {
    if (!strcmp(argv[0], "[")) {
        if (strcmp(argv[argc - 1], "]")) {
            say("[: missing ']'");
            return 2;
        }
        argc--;
    }
    return t_eval(argc - 1, argv + 1);
}

static int b_exit(int argc, char** argv) {
    int st = in_trap ? trap_last : S.last;
    if (argc > 1) {
        int64_t v;
        if (parse_int(argv[1], &v)) {
            say("exit: %s: not a number", argv[1]);
            st = 2;
        } else {
            st = (int)(v & 255);
        }
    }
    // With a job stopped, the first exit only warns, as bash's does: the
    // job would be hung up. Another exit before the jobs change goes.
    static int warned = -1;
    if (S.interactive) {
        jobs_update(JOBS_QUIET);
        int stopped = 0;
        for (int k = 0; k < njobs; k++) stopped += jobs[k].stopped;
        if (stopped && warned != job_clock) {
            warned = job_clock;
            say("exit: there are stopped jobs; exit again to end them");
            return 1;
        }
    }
    S.ctl = CTL_EXIT;
    S.exit_status = st;
    return st;
}

static int b_return(int argc, char** argv) {
    if (!S.fdepth && !S.dotdepth) {
        say("return: not in a function");
        return 1;
    }
    int st = S.last;
    if (argc > 1) {
        int64_t v;
        if (parse_int(argv[1], &v)) {
            say("return: %s: not a number", argv[1]);
            st = 2;
        } else {
            st = (int)(v & 255);
        }
    }
    S.ctl = CTL_RETURN;
    S.retval = st;
    return st;
}

static int loop_cmd(int argc, char** argv, int which) {
    int64_t n = 1;
    if (argc > 1 && (parse_int(argv[1], &n) || n < 1)) {
        say("%s: %s: not a count", argv[0], argv[1]);
        sh_abort(2);
        return 2;
    }
    if (!S.loops) return 0;
    if (n > S.loops) n = S.loops;
    S.ctl = which;
    S.ctln = (int)n;
    return 0;
}

static int b_break(int argc, char** argv) { return loop_cmd(argc, argv, CTL_BREAK); }
static int b_continue(int argc, char** argv) { return loop_cmd(argc, argv, CTL_CONTINUE); }

static int b_shift(int argc, char** argv) {
    int64_t n = 1;
    if (argc > 1 && (parse_int(argv[1], &n) || n < 0)) {
        say("shift: %s: not a count", argv[1]);
        sh_abort(2);
        return 2;
    }
    if (n > S.pc) {
        say("shift: can't shift that many");
        sh_abort(2);
        return 2;
    }
    for (int i = 0; i < n; i++) free(S.pv[i]);
    memmove(S.pv, S.pv + n, (size_t)(S.pc - n + 1) * sizeof *S.pv);
    S.pc -= (int)n;
    return 0;
}

static const char opt_letters[] = "eufx";
static const char* const opt_names[] = { "errexit", "nounset", "noglob", "xtrace" };

static int* opt_ref(char c) {
    switch (c) {
    case 'e': return &S.opt_e;
    case 'u': return &S.opt_u;
    case 'f': return &S.opt_f;
    case 'x': return &S.opt_x;
    }
    return 0;
}

static int var_cmp(const void* a, const void* b) { return strcmp((*(var_t* const*)a)->name, (*(var_t* const*)b)->name); }

// The variables, sorted, as name='value' after prefix: those set
// (which 0), exported (1) or read-only (2).
static void list_vars(const char* prefix, int which) {
    var_t** v = 0;
    int n = 0, cap = 0;
    for (int h = 0; h < NBUCKETS; h++) {
        for (var_t* x = vars[h]; x; x = x->next) {
            if (which == 1 ? !x->exported : which == 2 ? !x->ro : !x->val) continue;
            if (n == cap) v = xrealloc(v, (size_t)(cap = cap * 2 + 16) * sizeof *v);
            v[n++] = x;
        }
    }
    for (int i = 1; i < n; i++) {  // few enough to sort by insertion
        var_t* t = v[i];
        int j = i;
        while (j > 0 && var_cmp(&v[j - 1], &t) > 0) {
            v[j] = v[j - 1];
            j--;
        }
        v[j] = t;
    }
    str_t o = { 0, 0, 0 };
    for (int i = 0; i < n; i++) {
        sputs(&o, prefix);
        sputs(&o, v[i]->name);
        if (v[i]->val) {
            sputc(&o, '=');
            put_quoted(&o, v[i]->val);
        }
        sputc(&o, '\n');
    }
    if (o.n) bout(1, o.s, o.n);
    free(o.s);
    free(v);
}

static int b_set(int argc, char** argv) {
    if (argc == 1) {
        list_vars("", 0);
        return 0;
    }
    int a = 1, params = 0;
    for (; a < argc; a++) {
        char* s = argv[a];
        if ((s[0] != '-' && s[0] != '+') || !s[1]) {
            if (!strcmp(s, "-")) {  // ends the options
                a++;
                params = a < argc;
            }
            break;
        }
        if (!strcmp(s, "--")) {
            a++;
            params = 1;
            break;
        }
        int on = s[0] == '-';
        for (int i = 1; s[i]; i++) {
            if (s[i] == 'o') {
                if (a + 1 >= argc) {
                    str_t o = { 0, 0, 0 };
                    for (int k = 0; k < 4; k++) {
                        char line[40];
                        snprintf(line, sizeof line, "%-10s %s\n", opt_names[k], *opt_ref(opt_letters[k]) ? "on" : "off");
                        sputs(&o, line);
                    }
                    bout(1, o.s, o.n);
                    free(o.s);
                    continue;
                }
                const char* name = argv[++a];
                int k = 0;
                while (k < 4 && strcmp(name, opt_names[k])) k++;
                if (k == 4) {
                    say("set: %s: no such option", name);
                    sh_abort(2);
                    return 2;
                }
                *opt_ref(opt_letters[k]) = on;
                continue;
            }
            int* p = opt_ref(s[i]);
            if (!p) {
                say("set: %c%c: no such option", s[0], s[i]);
                sh_abort(2);
                return 2;
            }
            *p = on;
        }
    }
    if (a < argc) params = 1;
    if (params) set_params(argv + a, argc - a);
    return 0;
}

static int b_unset(int argc, char** argv) {
    int a = 1, fn = 0, st = 0;
    for (; a < argc && argv[a][0] == '-'; a++) {
        if (!strcmp(argv[a], "--")) {
            a++;
            break;
        }
        if (!strcmp(argv[a], "-f")) fn = 1;
        else if (!strcmp(argv[a], "-v")) fn = 0;
        else {
            say("unset: %s: no such option", argv[a]);
            return 2;
        }
    }
    for (; a < argc; a++) {
        if (fn) {
            fremove(argv[a]);
        } else if (!is_name(argv[a], (int)strlen(argv[a]))) {
            say("unset: %s: not a variable name", argv[a]);
            st = 1;
        } else if (vunset(argv[a]) < 0) {
            say("unset: %s: cannot unset: readonly variable", argv[a]);
            st = 1;
        }
    }
    return st;
}

static int is_ifs(const char* sep, char c) { return c && strchr(sep, c); }

static int b_read(int argc, char** argv) {
    int a = 1, raw = 0;
    for (; a < argc && argv[a][0] == '-' && argv[a][1]; a++) {
        if (!strcmp(argv[a], "--")) {
            a++;
            break;
        }
        if (strcmp(argv[a], "-r")) {
            say("read: %s: no such option", argv[a]);
            return 2;
        }
        raw = 1;
    }
    for (int k = a; k < argc; k++) {
        if (!is_name(argv[k], (int)strlen(argv[k]))) {
            say("read: %s: not a variable name", argv[k]);
            return 2;
        }
    }
    str_t line = { 0, 0, 0 }, esc = { 0, 0, 0 };  // esc: which characters a backslash kept as they are
    sput(&line, "", 0);
    sput(&esc, "", 0);
    int eof = 0;
    for (;;) {
        char c;
        int r = shos_read(0, &c, 1);
        if (r == -E_INTR) {
            if (sh_interrupted) {
                eof = 1;
                break;
            }
            continue;
        }
        if (r <= 0) {
            eof = 1;
            break;
        }
        if (c == '\n') break;
        if (c == '\\' && !raw) {
            do r = shos_read(0, &c, 1);
            while (r == -E_INTR && !sh_interrupted);
            if (r <= 0) {
                eof = 1;
                break;
            }
            if (c == '\n') continue;
            sputc(&line, c);
            sputc(&esc, 1);
            continue;
        }
        if (!c) continue;
        sputc(&line, c);
        sputc(&esc, 0);
    }
    const char* s = line.s;
    const char* e = esc.s;
    int n = line.n;
    if (a == argc) {
        if (vset("REPLY", s) < 0) eof = 1;
    } else {
        const char* sep = ifs();
#define SEP(k) (!e[k] && is_ifs(sep, s[k]))
#define WS(k) (SEP(k) && is_ifs_ws(s[k]))
        int i = 0;
        while (i < n && WS(i)) i++;
        for (int k = a; k < argc; k++) {
            int from = i, to;
            if (k == argc - 1) {
                to = n;
                while (to > from && WS(to - 1)) to--;
                i = n;
            } else {
                while (i < n && !SEP(i)) i++;
                to = i;
                while (i < n && WS(i)) i++;
                if (i < n && SEP(i)) {
                    i++;
                    while (i < n && WS(i)) i++;
                }
            }
            char* v = xstrndup(s + from, (size_t)(to - from));
            if (vset(argv[k], v) < 0) eof = 1;
            free(v);
        }
#undef SEP
#undef WS
    }
    free(line.s);
    free(esc.s);
    return eof ? 1 : 0;
}

static int read_file(const char* path, str_t* out) {
    int fd = shos_open(path, SHO_READ);
    if (fd < 0) return fd;
    read_all(fd, out);
    shos_close(fd);
    return 0;
}

static int b_dot(int argc, char** argv) {
    if (argc < 2) {
        say(".: needs a file name");
        sh_abort(2);
        return 2;
    }
    if (S.dotdepth >= MAX_CALLS) {
        say(".: files read each other too deeply");
        sh_abort(2);
        return 2;
    }
    str_t t = { 0, 0, 0 };
    int e = read_file(argv[1], &t);
    if (e < 0) {
        say(".: %s: %s", argv[1], shos_strerror(argv[1], -e));
        sh_abort(2);
        return 2;
    }
    char** opv = S.pv;
    int opc = S.pc, swap = argc > 2;
    if (swap) {
        S.pv = 0;
        S.pc = 0;
        set_params(argv + 2, argc - 2);
    }
    S.dotdepth++;
    S.last = 0;
    run_text(t.s ? t.s : "", t.n, 1, 0, 0);
    S.dotdepth--;
    int st = S.last;
    if (S.ctl == CTL_RETURN) {
        S.ctl = CTL_NONE;
        st = S.retval;
    }
    if (swap) {
        free_params();
        S.pv = opv;
        S.pc = opc;
    }
    free(t.s);
    return st;
}

static int b_eval(int argc, char** argv) {
    str_t t = { 0, 0, 0 };
    for (int a = 1; a < argc; a++) {
        if (a > 1) sputc(&t, ' ');
        sputs(&t, argv[a]);
    }
    S.last = 0;
    int n = t.n;
    char* text = n ? adup(t.s, n) : 0;
    free(t.s);
    if (n) run_text(text, n, 1, 0, 0);
    return S.last;
}

static int b_local(int argc, char** argv) {
    int st = 0;
    if (!S.frame) {
        say("local: not in a function");
        return 2;
    }
    for (int a = 1; a < argc; a++) {
        char* s = argv[a];
        int eq = 0;
        while (s[eq] && s[eq] != '=') eq++;
        if (!is_name(s, eq)) {
            say("local: %s: not a variable name", s);
            return 2;
        }
        if (is_ro(s, eq)) {
            say("local: %.*s: readonly variable", eq, s);
            st = 1;
            continue;
        }
        save_var(S.frame, s, eq);
        if (s[eq]) vsetn(s, eq, s + eq + 1);
    }
    return st;
}

// export and readonly: [-p] [name[=value] ...]. Without names, the
// list, written so that the shell can read it back.
static int mark_vars(int argc, char** argv, int ro) {
    const char* what = ro ? "readonly" : "export";
    int a = 1, st = 0;
    if (a < argc && !strcmp(argv[a], "-p")) a++;
    if (a < argc && !strcmp(argv[a], "--")) a++;
    if (a >= argc) {
        list_vars(ro ? "readonly " : "export ", ro ? 2 : 1);
        return 0;
    }
    for (; a < argc; a++) {
        char* s = argv[a];
        int eq = 0;
        while (s[eq] && s[eq] != '=') eq++;
        if (!is_name(s, eq)) {
            say("%s: %s: not a variable name", what, s);
            st = 1;
            continue;
        }
        if (s[eq] && vsetn(s, eq, s + eq + 1) < 0) {
            sh_abort(2);
            return 2;
        }
        var_t* v = vmake(s, eq);  // if not set yet, it is still marked
        if (ro) v->ro = 1;
        else v->exported = 1;
    }
    return st;
}

static int b_export(int argc, char** argv) { return mark_vars(argc, argv, 0); }
static int b_readonly(int argc, char** argv) { return mark_vars(argc, argv, 1); }

static void bg_forget(int k) {
    memmove(S.bgids + k, S.bgids + k + 1, (size_t)(S.nbg - k - 1) * sizeof *S.bgids);
    S.nbg--;
}

static void trap_line(str_t* o, int k) {
    sputs(o, "trap -- ");
    if (traps[k]) put_quoted(o, traps[k]);
    else sputc(o, '-');
    sputc(o, ' ');
    sputs(o, trap_names[k]);
    sputc(o, '\n');
}

// trap [-p] [action] condition...: action "" ignores them, - (or a first
// operand that is a number) puts the default back, anything else runs
// when the signal comes or (EXIT, 0) the shell ends. Alone, it lists
// what is set; -p lists the conditions named, or all of them.
static int b_trap(int argc, char** argv) {
    int a = 1, list = 0, st = 0;
    if (a < argc && !strcmp(argv[a], "-p")) {
        list = 1;
        a++;
    }
    if (a < argc && !strcmp(argv[a], "--")) a++;
    if (list || a == argc) {
        str_t o = { 0, 0, 0 };
        sput(&o, "", 0);
        if (a == argc) {
            for (int k = 0; k < NTRAP; k++)
                if (trap_names[k] && (traps[k] || list)) trap_line(&o, k);
        }
        for (; a < argc; a++) {
            int k = trap_cond(argv[a]);
            if (k < 0) {
                say("trap: %s: no such signal", argv[a]);
                st = 1;
            } else {
                trap_line(&o, k);
            }
        }
        bout(1, o.s, o.n);
        free(o.s);
        return st;
    }
    const char* action = argv[a];
    int number = *action != 0;
    for (const char* c = action; *c; c++)
        if (!is_digit((unsigned char)*c)) number = 0;
    int reset = number || !strcmp(action, "-");
    if (!number) a++;
    if (a == argc) {
        say("trap: usage: trap [-p] [action] condition...");
        return 2;
    }
    for (; a < argc; a++) {
        int k = trap_cond(argv[a]);
        if (k < 0) {
            say("trap: %s: no such signal", argv[a]);
            st = 1;
            continue;
        }
        int was_ignored = (start_ignored >> k & 1) != 0;
        if (k && was_ignored && !S.interactive) continue;  // POSIX: it stays ignored
        if (k && shos_trap(k, reset ? SHT_DEFAULT : *action ? SHT_CATCH : SHT_IGNORE) < 0) continue;  // KILL, STOP
        free(traps[k]);
        traps[k] = !reset ? xstrdup(action) : was_ignored ? xstrdup("") : 0;
    }
    return st;
}

// getopts optstring name [arg...]: the next option of the arguments, or
// of $1..., from where OPTIND says. Status 1 once they run out. Where in
// a bundle like -ab it is stays in gopt_pos; any assignment to OPTIND
// starts it over.
static void set_optind(int64_t ind) {
    char b[24];
    snprintf(b, sizeof b, "%lld", (long long)ind);
    vset("OPTIND", b);
}

static int b_getopts(int argc, char** argv) {
    if (argc < 3) {
        say("getopts: usage: getopts optstring name [arg ...]");
        return 2;
    }
    const char* opts = argv[1];
    const char* name = argv[2];
    if (!is_name(name, (int)strlen(name))) {
        say("getopts: %s: not a variable name", name);
        return 2;
    }
    if (is_ro(name, (int)strlen(name))) {
        ro_error(name, (int)strlen(name));
        return 2;
    }
    char** args = argc > 3 ? argv + 3 : S.pv;
    int nargs = argc > 3 ? argc - 3 : S.pc;
    int silent = *opts == ':';
    int64_t ind = 1;
    const char* v = vget("OPTIND");
    if (!v || parse_int(v, &ind) || ind < 1) ind = 1;
    int pos = gopt_pos;
    const char* a = ind <= nargs ? args[ind - 1] : 0;
    if (a && pos && pos >= (int)strlen(a)) pos = 0;
    if (!a || (!pos && (a[0] != '-' || !a[1] || !strcmp(a, "--")))) {
        if (a && !strcmp(a, "--")) ind++;
        vset(name, "?");
        vunset("OPTARG");
        set_optind(ind);
        gopt_pos = 0;
        return 1;
    }
    if (!pos) pos = 1;
    char c[2] = { a[pos++], 0 };
    int done = !a[pos];
    const char* o = c[0] == ':' ? 0 : strchr(opts, c[0]);
    if (!o) {
        if (!silent) say("getopts: illegal option -- %s", c);
        vset(name, "?");
        if (silent) vset("OPTARG", c); else vunset("OPTARG");
    } else if (o[1] != ':') {
        vset(name, c);
        vunset("OPTARG");
    } else if (!done || ind < nargs) {
        vset(name, c);
        vset("OPTARG", !done ? a + pos : args[ind++]);
        done = 1;
    } else if (silent) {
        vset(name, ":");
        vset("OPTARG", c);
    } else {
        say("getopts: option requires an argument -- %s", c);
        vset(name, "?");
        vunset("OPTARG");
    }
    if (done) {
        ind++;
        pos = 0;
    }
    set_optind(ind);
    gopt_pos = pos;
    return 0;
}

// The job task id is the leader or last task of, or -1.
static int job_with(int id) {
    for (int k = 0; k < njobs; k++)
        if (jobs[k].lead == id || jobs[k].last == id) return k;
    return -1;
}

static int bg_index(int id) {
    for (int k = 0; k < S.nbg; k++)
        if (S.bgids[k] == id) return k;
    return -1;
}

// For wait: waits for task id, run in the background, to end: its status.
// A job that is or becomes stopped is not waited for, as with bash: wait
// says so and gives 128 + the signal, with *stopped set. (So with job
// control it waits for the job, every task of it, which is what a stop
// is told by.)
static int wait_bg(int id, int* stopped) {
    *stopped = 0;
    wait_cut = 0;
    int k = job_with(id);
    while (k >= 0 && !jobs[k].ended) {
        if (jobs[k].stopped) {
            say("wait: job %d is stopped", jobs[k].num);
            *stopped = 1;
            return 128 + jobs[k].sig;
        }
        int sig = 0, r = shos_job_wait(jobs[k].lead, 0, &sig);
        if (r == -E_INTR) {
            wait_cut = 1;
            if (sh_interrupted) return 128 + SIG_INT;
            if (sh_trap_any && !in_trap) return 128 + trap_sig();
            wait_cut = 0;
        } else if (r == SHW_STOPPED) {
            jobs[k].stopped = 1;
            jobs[k].sig = sig;
            jobs[k].used = ++job_clock;
        } else if (r == SHW_CONTINUED) {
            jobs[k].stopped = 0;
        } else {
            break;  // ended (the prompt says Done), or not known
        }
    }
    return wait_task(id, 0, 1);
}

static int b_wait(int argc, char** argv) {
    if (S.interactive) jobs_update(JOBS_KEEP);
    if (argc == 1) {
        for (int i = 0; i < S.nbg && !stop();) {
            int stopped, st = wait_bg(S.bgids[i], &stopped);
            if (wait_cut) return st;
            if (stopped) i++;
            else bg_forget(i);
        }
        for (int k = 0; k < njobs && !stop(); k++)  // stopped in the foreground
            if (jobs[k].stopped && bg_index(jobs[k].lead) < 0 && bg_index(jobs[k].last) < 0)
                say("wait: job %d is stopped", jobs[k].num);
        return 0;
    }
    int st = 0;
    for (int a = 1; a < argc && !stop(); a++) {
        int64_t id;
        if (argv[a][0] == '%' && S.interactive) {
            int j = job_spec("wait", argv[a]);
            if (j < 0) {
                st = 127;
                continue;
            }
            id = bg_index(jobs[j].lead) >= 0 ? jobs[j].lead : jobs[j].last;
        } else if (parse_int(argv[a], &id) || id <= 0) {
            say("wait: %s: not a task id", argv[a]);
            st = 2;
            continue;
        }
        int j = job_with((int)id);
        if (bg_index((int)id) < 0 && (j < 0 || !jobs[j].stopped)) {
            st = 127;
            continue;
        }
        int stopped;
        st = wait_bg((int)id, &stopped);
        if (wait_cut) return st;
        int k = bg_index((int)id);
        if (!stopped && k >= 0) bg_forget(k);
    }
    return st;
}

// The job fg or bg is about: argv[1], or the current one.
static int job_arg(int argc, char** argv) {
    if (!S.interactive) {
        say("%s: no job control here", argv[0]);
        return -1;
    }
    if (argc > 2) {
        say("%s: one job at a time", argv[0]);
        return -1;
    }
    int k = job_spec(argv[0], argc == 2 ? argv[1] : "%+");
    if (k >= 0 && jobs[k].ended) {
        say("%s: job %d has ended", argv[0], jobs[k].num);
        return -1;
    }
    return k;
}

static int b_jobs(int argc, char** argv) {
    int ids = argc == 2 && !strcmp(argv[1], "-l");
    if (argc > 1 && !ids) {
        say("jobs: only -l");
        return 2;
    }
    jobs_update(JOBS_KEEP);
    str_t o = { 0, 0, 0 };
    sput(&o, "", 0);
    for (int k = 0; k < njobs; k++) job_line(k, ids, &o);
    bout(1, o.s, o.n);
    free(o.s);
    for (int k = njobs - 1; k >= 0; k--)  // said, so done with
        if (jobs[k].ended) job_del(k);
    return 0;
}

static int b_fg(int argc, char** argv) {
    int k = job_arg(argc, argv);
    if (k < 0) return 1;
    int lead = jobs[k].lead, last = jobs[k].last, st;
    str_t o = { 0, 0, 0 };
    sputs(&o, jobs[k].text);
    sputc(&o, '\n');
    bout(1, o.s, o.n);
    free(o.s);
    int r = shos_tty_fg(lead);
    if (r < 0) {
        say("fg: %s", shos_strerror("fg", -r));
        return 1;
    }
    if (jobs[k].stopped) shos_kill(-lead, SIG_CONT);
    jobs[k].stopped = 0;
    jobs[k].used = ++job_clock;
    if (!fg_wait(lead, last, 0, 0, &st)) return st;
    if ((k = job_of(lead)) >= 0) job_del(k);
    if ((k = bg_index(lead)) >= 0) bg_forget(k);
    if ((k = bg_index(last)) >= 0) bg_forget(k);
    st = wait_task(last, 1, 0);
    shos_job_done(lead);
    return st;
}

static int b_bg(int argc, char** argv) {
    int k = job_arg(argc, argv);
    if (k < 0) return 1;
    if (jobs[k].stopped) {
        int r = shos_kill(-jobs[k].lead, SIG_CONT);
        if (r < 0) {
            say("bg: %s", shos_strerror("bg", -r));
            return 1;
        }
        jobs[k].stopped = 0;
        jobs[k].used = ++job_clock;
    }
    if (bg_index(jobs[k].lead) < 0 && bg_index(jobs[k].last) < 0) bg_remember(jobs[k].last);
    str_t o = { 0, 0, 0 };
    job_line(k, 0, &o);
    bout(1, o.s, o.n);
    free(o.s);
    return 0;
}

static int b_cd(int argc, char** argv) {
    const char* home = vget("HOME");
    const char* dir = argc > 1 ? argv[1] : home && *home ? home : "/";
    int show = 0;
    if (!strcmp(dir, "-")) {
        dir = vget("OLDPWD");
        if (!dir) {
            say("cd: OLDPWD not set");
            return 1;
        }
        show = 1;
    }
    char old[PBUF], cwd[PBUF + 1];
    if (shos_getcwd(old, sizeof old) < 0) old[0] = 0;
    int r = shos_chdir(dir);
    if (r < 0) {
        say("cd: %s: %s", dir, shos_strerror(dir, -r));
        return 1;
    }
    if (old[0]) vset("OLDPWD", old);
    if (shos_getcwd(cwd, PBUF) >= 0) {
        vset("PWD", cwd);
        if (show) {
            size_t n = strlen(cwd);
            cwd[n] = '\n';
            bout(1, cwd, (int)n + 1);
        }
    }
    return 0;
}

// exec PROG: the shell becomes PROG, keeping its task, its job and its
// descriptors (not the ones it keeps for itself). Only if that fails
// does exec return: a shell reading a script or -c ends, with 127 or
// 126, and the prompt stays (as bash's does).
static int b_exec(int argc, char** argv) {
    if (argc < 2) return 0;  // (the redirections stay: run_builtin)
    char** av = argv + 1;
    char** env = builtin_env();
    int e = shos_exec(av[0], av, env);
    if (e == -E_NOEXEC) {
        argv_t a = { 0, 0, 0 };
        script_argv(&a, av);
        e = shos_exec(SHOS_SELF, a.v, env);
        free(a.v);
    }
    int st = prog_failed(av[0], e, -1, 1);
    if (!S.interactive && !S.ctl) {
        S.ctl = CTL_EXIT;
        S.exit_status = st;
    }
    return st;
}

static const sh_builtin_t* core_find(const char* name);
static const sh_builtin_t* ext_find(const char* name);

static int is_keyword(const char* s) {
    static const char* const kw[] = { "!", "{", "}", "case", "do", "done", "elif", "else", "esac",
                                      "fi", "for", "if", "in", "then", "until", "while" };
    for (size_t i = 0; i < sizeof kw / sizeof *kw; i++)
        if (!strcmp(s, kw[i])) return 1;
    return 0;
}

// What each name would run, looked for as the shell looks for it: as
// command -v (a word, or the program's path) or as type (verbose).
// 1 if any is not found.
static int describe(int n, char** names, int verbose, const char* who) {
    int st = 0;
    str_t o = { 0, 0, 0 };
    for (int i = 0; i < n; i++) {
        const char* name = names[i];
        const sh_builtin_t* b;
        char path[PBUF];
        const char* what = 0;  // for type: what it is
        const char* show = name;  // for command -v
        alias_t* al = alias_find(name, (int)strlen(name));
        if (al) {
            if (verbose) {
                sputs(&o, name);
                sputs(&o, " is aliased to `");
                sputs(&o, al->val);
                sputs(&o, "'\n");
            } else {
                sputs(&o, "alias ");
                sputs(&o, name);
                sputc(&o, '=');
                put_quoted(&o, al->val);
                sputc(&o, '\n');
            }
            continue;
        } else if (is_keyword(name)) {
            what = "a shell keyword";
        } else if (ffind(name)) {
            what = "a function";
        } else if ((b = core_find(name)) || (b = ext_find(name))) {
            what = b->flags & SHB_SPECIAL ? "a special shell builtin" : "a shell builtin";
        } else if (shos_which(name, vget("PATH"), path, sizeof path)) {
            show = path;
        } else {
            if (verbose) say("%s: %s: not found", who, name);
            st = 1;
            continue;
        }
        if (!verbose) {
            sputs(&o, show);
        } else {
            sputs(&o, name);
            sputs(&o, " is ");
            sputs(&o, what ? what : show);
        }
        sputc(&o, '\n');
    }
    if (o.n) bout(1, o.s, o.n);
    free(o.s);
    return st;
}

// alias [-p] [name[=value]]: alone, the aliases as name='value'
// (-p: as alias commands).
static int b_alias(int argc, char** argv) {
    int a = 1, p = 0;
    for (; a < argc && argv[a][0] == '-' && argv[a][1]; a++) {
        if (!strcmp(argv[a], "--")) {
            a++;
            break;
        }
        for (const char* o = argv[a] + 1; *o; o++) {
            if (*o != 'p') {
                say("alias: -%c: no such option", *o);
                return 2;
            }
            p = 1;
        }
    }
    int st = 0;
    str_t o = { 0, 0, 0 };
    if (a == argc || p) {
        for (alias_t* x = aliases; x; x = x->next) {
            if (p) sputs(&o, "alias ");
            if (p && x->name[0] == '-') sputs(&o, "-- ");
            sputs(&o, x->name);
            sputc(&o, '=');
            put_quoted(&o, x->val);
            sputc(&o, '\n');
        }
    }
    for (; a < argc; a++) {
        const char* s = argv[a];
        const char* eq = strchr(s, '=');
        int n = eq ? (int)(eq - s) : (int)strlen(s);
        if (eq) {
            if (!is_alias_name(s, n)) {
                say("alias: %.*s: not a name an alias can have", n, s);
                st = 1;
                continue;
            }
            alias_set(s, n, eq + 1);
            continue;
        }
        alias_t* x = alias_find(s, n);
        if (!x) {
            say("alias: %s: not found", s);
            st = 1;
            continue;
        }
        sputs(&o, x->name);
        sputc(&o, '=');
        put_quoted(&o, x->val);
        sputc(&o, '\n');
    }
    if (o.n) bout(1, o.s, o.n);
    free(o.s);
    return st;
}

static int b_unalias(int argc, char** argv) {
    int a = 1;
    if (a < argc && !strcmp(argv[a], "-a")) {
        while (aliases) alias_drop(aliases->name);
        return 0;
    }
    if (a < argc && !strcmp(argv[a], "--")) a++;
    int st = 0;
    for (; a < argc; a++) {
        if (alias_drop(argv[a]) < 0) {
            say("unalias: %s: not found", argv[a]);
            st = 1;
        }
    }
    return st;
}

static int b_type(int argc, char** argv) {
    int a = 1;
    if (a < argc && !strcmp(argv[a], "--")) a++;
    return describe(argc - a, argv + a, 1, "type");
}

// command [-p] name [args]: name run as a builtin or a program, not a
// function, and not as a special builtin (its assignments go, an error
// does not end the shell). -v and -V: what it would run.
static int b_command(int argc, char** argv) {
    int a = 1, desc = 0;
    for (; a < argc && argv[a][0] == '-' && argv[a][1]; a++) {
        if (!strcmp(argv[a], "--")) {
            a++;
            break;
        }
        for (const char* o = argv[a] + 1; *o; o++) {
            if (*o == 'v' || *o == 'V') desc = *o;
            else if (*o != 'p') {
                say("command: -%c: no such option", *o);
                return 2;
            }
        }
    }
    if (desc) return describe(argc - a, argv + a, desc == 'V', "command");
    if (a >= argc) return 0;
    const sh_builtin_t* b = core_find(argv[a]);
    if (!b) b = ext_find(argv[a]);
    if (b) return b->fn(argc - a, argv + a);
    return run_argv(argv + a);
}

static int b_run(int argc, char** argv) {
    if (argc < 2) {
        say("run: needs a program");
        return 2;
    }
    return run_argv(argv + 1);
}

static const sh_builtin_t core[] = {
    { ":", SHB_PURE | SHB_SPECIAL, b_true, "", "do nothing, successfully" },
    { ".", SHB_SPECIAL, b_dot, "<file> [args]", "run the commands in a file, in this shell" },
    { "[", SHB_PURE, b_test, "<test> ]", "the same as test" },
    { "alias", 0, b_alias, "[-p] [name[=value]]", "give a command a short name, or list those given" },
    { "bg", 0, b_bg, "[%job]", "let a stopped job go on, in the background" },
    { "break", SHB_SPECIAL, b_break, "[n]", "leave the loop (or n loops)" },
    { "cd", 0, b_cd, "[dir]", "change directory (alone: $HOME, or the root; -: the one before)" },
    { "command", 0, b_command, "[-v|-V] <name> [args]", "run a builtin or program, not a function; -v, -V: say what it is" },
    { "continue", SHB_SPECIAL, b_continue, "[n]", "go on with the loop's next round" },
    { "echo", SHB_PURE, b_echo, "[-neE] [text]", "write the words" },
    { "eval", SHB_SPECIAL, b_eval, "[text]", "run the words as commands" },
    { "exec", SHB_SPECIAL, b_exec, "[prog [args]]", "run a program and end; alone, keep its redirections" },
    { "exit", SHB_SPECIAL, b_exit, "[status]", "end this shell" },
    { "export", SHB_SPECIAL, b_export, "[-p] [name[=value]]", "pass variables on to the programs it starts" },
    { "false", SHB_PURE, b_false, "", "fail" },
    { "fg", 0, b_fg, "[%job]", "bring a job to the foreground, going on if it was stopped" },
    { "getopts", 0, b_getopts, "<optstring> <name> [args]", "take the next option from the arguments" },
    { "jobs", 0, b_jobs, "[-l]", "list the jobs stopped or started with & (-l: with their ids)" },
    { "local", SHB_SPECIAL, b_local, "name[=value]", "a variable of the function's own" },
    { "printf", SHB_PURE, b_printf, "<format> [args]", "write formatted text" },
    { "pwd", SHB_PURE, b_pwd, "", "show the current directory" },
    { "read", 0, b_read, "[-r] [names]", "read a line into variables" },
    { "readonly", SHB_SPECIAL, b_readonly, "[-p] [name[=value]]", "make variables read-only" },
    { "return", SHB_SPECIAL, b_return, "[status]", "leave the function" },
    { "run", 0, b_run, "<prog> [args]", "run a program, not a command of the same name" },
    { "set", SHB_SPECIAL, b_set, "[-euxf] [-o opt] [-- args]", "set options or the arguments; alone, list variables" },
    { "shift", SHB_SPECIAL, b_shift, "[n]", "drop the first arguments" },
    { "test", SHB_PURE, b_test, "<test>", "check files, text and numbers" },
    { "trap", SHB_SPECIAL, b_trap, "[-p] [action] signals", "run commands when a signal comes, or EXIT" },
    { "true", SHB_PURE, b_true, "", "succeed" },
    { "type", SHB_PURE, b_type, "<names>", "say what each name is: keyword, function, builtin or program" },
    { "unalias", 0, b_unalias, "[-a] names", "forget aliases (-a: all)" },
    { "unset", SHB_SPECIAL, b_unset, "[-f] names", "forget variables (-f: functions)" },
    { "wait", 0, b_wait, "[ids|%job]", "wait for commands started with &" },
};

static const sh_builtin_t* core_find(const char* name) {
    for (size_t i = 0; i < sizeof core / sizeof *core; i++)
        if (!strcmp(core[i].name, name)) return &core[i];
    return 0;
}

static const sh_builtin_t* ext_find(const char* name) {
    if (!S.front) return 0;
    for (int i = 0; i < S.front->nbuiltins; i++)
        if (!strcmp(S.front->builtins[i].name, name)) return &S.front->builtins[i];
    return 0;
}

const sh_builtin_t* sh_core_builtins(int* n) {
    *n = (int)(sizeof core / sizeof *core);
    return core;
}

// ---- The shell as a whole ----

static int finish(void) {
    int st = S.last;
    if (S.ctl == CTL_EXIT) st = S.exit_status;
    else if (S.ctl == CTL_ABORT) st = S.abort_status;
    else if (S.ctl == CTL_RETURN) st = S.retval;
    return exit_trap(st & 255) & 255;
}

int sh_main(const sh_front_t* front, int argc, char** argv) {
    S.front = front;
    S.pid = shos_getpid();
    start_ignored = shos_ignored();
    for (int k = 1; k < NTRAP; k++)
        if (start_ignored >> k & 1 && trap_names[k]) traps[k] = xstrdup("");
    S.arg0 = xstrdup(argc > 0 && argv[0] ? argv[0] : "sh");
    for (char* const* e = shos_environ(); e && *e; e++) {  // its variables, exported
        int eq = 0;
        while ((*e)[eq] && (*e)[eq] != '=') eq++;
        if (!(*e)[eq] || !is_name(*e, eq)) continue;
        vput(*e, eq, *e + eq + 1);
        vfind(*e, eq)->exported = 1;
    }
    char cwd[PBUF];
    if (shos_getcwd(cwd, sizeof cwd) >= 0) {  // as bash and dash: the real one, exported
        vset("PWD", cwd);
        vfind("PWD", 3)->exported = 1;
    }
    vset("OPTIND", "1");
    set_params(0, 0);
    int a = 1, cmd = 0, from_stdin = 0, interactive = 0;
    for (; a < argc; a++) {
        char* s = argv[a];
        if ((s[0] != '-' && s[0] != '+') || !s[1]) {
            if (!strcmp(s, "-")) a++;
            break;
        }
        if (!strcmp(s, "--")) {
            a++;
            break;
        }
        int on = s[0] == '-';
        for (int i = 1; s[i]; i++) {
            int* p = opt_ref(s[i]);
            if (p) *p = on;
            else if (s[i] == 'c') cmd = 1;
            else if (s[i] == 's') from_stdin = 1;
            else if (s[i] == 'i') interactive = 1;
            else {
                say("%c%c: no such option", s[0], s[i]);
                return 2;
            }
        }
    }
    if (cmd) {
        if (a >= argc) {
            say("-c: needs the commands to run");
            return 2;
        }
        const char* text = argv[a++];
        if (a < argc) {
            free(S.arg0);
            S.arg0 = xstrdup(argv[a++]);
        }
        set_params(argv + a, argc - a);
        run_text(text, (int)strlen(text), 1, 0, 0);
        return finish();
    }
    if (a < argc && !from_stdin) {
        str_t t = { 0, 0, 0 };
        int e = read_file(argv[a], &t);
        if (e < 0) {
            say("%s: %s", argv[a], shos_strerror(argv[a], -e));
            return 127;
        }
        free(S.arg0);
        S.arg0 = xstrdup(argv[a++]);
        set_params(argv + a, argc - a);
        run_text(t.s ? t.s : "", t.n, 1, 0, 0);
        free(t.s);
        return finish();
    }
    set_params(argv + a, argc - a);
    if (interactive || (!from_stdin && shos_isatty(0))) {
        S.interactive = 1;
        S.ui = 1;
        return SH_INTERACTIVE;
    }
    // Commands from standard input, read a line at a time so that what
    // they read themselves (read, a program) comes after them.
    str_t buf = { 0, 0, 0 };
    int skip = 0;
    for (;;) {
        int eof = 1;
        for (;;) {
            char c;
            int r = shos_read(0, &c, 1);
            if (r == -E_INTR) continue;
            if (r <= 0) break;
            sputc(&buf, c);
            if (c == '\n') {
                eof = 0;
                break;
            }
        }
        if (buf.n > skip) {
            int more_at = 0;
            int r = run_text(buf.s + skip, buf.n - skip, eof, &more_at, 0);
            if (S.ctl) break;
            if (r == P_MORE) {
                skip += more_at;
            } else {
                buf.n = 0;
                skip = 0;
            }
        }
        if (eof) break;
    }
    free(buf.s);
    return finish();
}

int sh_feed(const char* text) {
    if (!text) {
        S.feed_skip = 0;
        return SH_DONE;
    }
    int n = (int)strlen(text);
    if (S.feed_skip > n) S.feed_skip = 0;
    sh_interrupted = 0;
    int more_at = 0;
    int r = run_text(text + S.feed_skip, n - S.feed_skip, 0, &more_at, 1);
    if (r == P_MORE && !S.ctl) {
        S.feed_skip += more_at;
        return SH_MORE;
    }
    S.feed_skip = 0;
    if (S.ctl == CTL_EXIT) {
        S.exit_asked = 1;
    } else {
        if (S.ctl == CTL_ABORT) S.last = S.abort_status;
        S.ctl = CTL_NONE;
    }
    sh_interrupted = 0;
    return SH_DONE;
}

int sh_exit_asked(int* status) {
    if (!S.exit_asked) return 0;
    S.exit_status = exit_trap(S.exit_status & 255);
    *status = S.exit_status & 255;
    return 1;
}

void sh_run_traps(void) {
    run_traps();
    if (S.ctl != CTL_EXIT) S.ctl = CTL_NONE;
    else S.exit_asked = 1;
}

int sh_trapped(int sig) { return sig > 0 && sig < NTRAP && traps[sig]; }
