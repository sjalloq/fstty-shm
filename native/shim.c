/* C shim over libsst2: opens SHM dumps and reads their hierarchy and values.
 * See shim.h for the interface.
 *
 * Built using the SHM interface defined in the ondas library
 * (https://github.com/kleverhq/ondas, Apache-2.0).
 */
#define _POSIX_C_SOURCE 200809L
#include "shim.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef uintptr_t SstHandle;
typedef struct { uint64_t tick, sequence; } SstTime;
_Static_assert(sizeof(SstTime) == 16, "SST2 ABI layout");

/* Property codes, all as used by ondas. Names are ours; where ondas does not
 * say what a code means, the name says how it is used. */
enum {
    P_END_LIST = 0x10,       /* always the last list argument */
    P_IS_ERROR = 0x12,       /* > 0 on an error object */
    P_ERROR_TEXT = 0x1a,     /* error object message */
    P_LANGUAGE = 0x103,      /* == LANG_VHDL (7) on a VHDL scope or variable */
    P_FIRST_TIME = 0x106,    /* file handle: first time */
    P_REAL = 0x107,          /* cursor: value as double */
    P_NAME = 0x10a,          /* object name */
    P_SCOPE_KIND = 0x113,    /* scope kind */
    P_LAST_TIME = 0x116,     /* file handle: last time */
    P_INDEX_LEFT = 0x11b,    /* type: left index, big-endian raw bytes */
    P_LOAD = 0x12f,          /* load a variable's history */
    P_CURRENT_TIME = 0x136,  /* cursor: time of the current record */
    P_UNLOAD = 0x13f, /* releases what P_LOAD loaded */
    P_IDENTITY = 0x13d,      /* variable: the history it shows; ondas keys aliases by it */
    P_NEXT_TIME = 0x146,     /* cursor: time of the next record */
    P_DEFINITION = 0x14e,    /* scope: definition object */
    P_VALUE_TEXT = 0x15a, /* cursor: value text (one char per bit for bit types) */
    P_RAW_BITS = 0x164, /* bit count; ondas accepts only 32 or 64 on an index type */
    P_TYPE_KIND = 0x173, /* type kind; >= 0 marks a child as a variable */
    P_ADVANCE = 0x17f,       /* cursor: advance, or seek with P_POSITION */
    P_ARRAY_COUNT = 0x184,   /* type: element count */
    P_HAS_RANGE = 0x192,     /* type: > 0, or a VHDL variable, where ondas reads a range */
    P_TIME_UNIT = 0x1ae,     /* on handle 1: the time unit object */
    P_RANGE_GUARD = 0x1b2,   /* type: ondas reads a range only when 0 */
    P_ARG_1B3 = 0x1b3, /* list argument (1 at create) */
    P_TIMESCALE = 0x194, /* time unit: timescale exponent */
    P_TYPE = 0x1be,          /* variable: type object */
    P_INDEX_TYPE = 0x1de,    /* type: index type object, 0 if none */
    P_ASCENDING = 0x1a2,     /* type: > 0 for an ascending range */
    P_STATE = 0x1a3, /* cursor: < 0 unavailable; events need 2 */
    P_POSITION = 0x126,      /* list argument: seek target time */
    P_CREATE = 0x22e,        /* create a value cursor */
    P_CHILD_SCOPES = 0x2ae,  /* enumerate child scopes (ondas checks each for a variable) */
    P_CHILD_VARS = 0x2be,    /* enumerate child variables */
    P_TYPE_WIDTH = 0x3d4,    /* type: width in bits */
};
enum { TK_EVENT = 1, TK_BITS = 2, TK_BITS_ARRAY = 4, TK_REAL = 5, TK_STRING = 7 };
/* Seen on dumps, not in ondas: an assertion has type kind 3. The library
 * lists counters inside it (checks, finishes, failures, disables). */
enum { TK_ASSERTION = 3 };
enum { SCOPE_ARCHITECTURE = 3, SCOPE_ARRAY = 10 };
enum { LANG_VHDL = 7 };
enum { STATE_EVENT_SKIP = 1, STATE_EVENT = 2 };

/* The library entry points, bound once per process and never unloaded:
 * sst2Init is called once, as ondas does. */
static struct {
    void *lib;
    int (*init)(void);
    int (*open_file)(const char *, SstHandle *, int (*)(void *, int), void *);
    int (*close)(SstHandle);
    int (*get)(int, SstHandle);
    int (*get_int)(int, SstHandle, int *);
    int (*get_real)(int, SstHandle, double *);
    const char *(*get_sstr)(int, SstHandle);
    int (*get_xvalseq)(int, SstHandle, SstTime *);
    SstHandle (*handle)(int, SstHandle);
    SstHandle (*handle_pl)(int, SstHandle, ...);
    SstHandle (*iterate)(int, SstHandle);
    SstHandle (*scan)(SstHandle);
    void (*del)(SstHandle);
    /* Optional: NULL in a library without it. ondas builds without alias
     * identity for those. */
    SstHandle (*get_xref)(int, SstHandle);
} S;
static SstHandle session; /* 0 when no session is open */

#define PATH_CAP 4096

static int fail(char *err, size_t cap, int code, const char *fmt, ...) {
    if (cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return code;
}

static int load_library(char *err, size_t cap) {
    if (S.lib) return SHM_OK;
    char path[PATH_CAP];
    const char *lib = getenv("SST2_LIB");
    if (lib && *lib) {
        if (snprintf(path, sizeof path, "%s", lib) >= (int)sizeof path)
            return fail(err, cap, SHM_E_LIBRARY, "SST2_LIB is too long");
    } else {
        const char *home = getenv("XCELIUM_HOME");
        if (!home || !*home)
            return fail(err, cap, SHM_E_LIBRARY,
                        "cannot locate libsst2.so: set SST2_LIB to the library file "
                        "or XCELIUM_HOME to the Xcelium install");
        if (snprintf(path, sizeof path, "%s/tools/lib/64bit/libsst2.so", home) >= (int)sizeof path)
            return fail(err, cap, SHM_E_LIBRARY, "XCELIUM_HOME is too long");
    }
    /* zlib, as ondas links it (reference/ondas/build.rs). */
    (void)dlopen("libz.so.1", RTLD_NOW | RTLD_GLOBAL);
    void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) return fail(err, cap, SHM_E_LIBRARY, "cannot load %s: %s", path, dlerror());

    const char *missing = NULL;
    void *sym;
#define BIND(field, name)                                  \
    do {                                                   \
        sym = dlsym(handle, name);                         \
        if (!sym && !missing) missing = name;              \
        memcpy(&S.field, &sym, sizeof sym);                \
    } while (0)
    /* sst2Init by its C name, else by its C++ name. */
    sym = dlsym(handle, "sst2Init");
    if (!sym) BIND(init, "_Z8sst2Initv");
    else memcpy(&S.init, &sym, sizeof sym);
    BIND(open_file, "drOpenFile");
    BIND(close, "drClose");
    BIND(get, "da_get");
    BIND(get_int, "da_get_int");
    BIND(get_real, "da_get_real");
    BIND(get_sstr, "da_get_sstr");
    BIND(get_xvalseq, "da_get_xvalseq");
    BIND(handle, "da_handle");
    BIND(handle_pl, "da_handle_pl");
    BIND(iterate, "da_iterate");
    BIND(scan, "da_scan");
    BIND(del, "da_delete");
#undef BIND
    sym = dlsym(handle, "da_get_xref");
    memcpy(&S.get_xref, &sym, sizeof sym);
    if (missing) {
        dlclose(handle);
        return fail(err, cap, SHM_E_LIBRARY, "%s does not export %s", path, missing);
    }
    if (S.init() != 1) {
        dlclose(handle);
        return fail(err, cap, SHM_E_LIBRARY, "sst2Init failed in %s", path);
    }
    S.lib = handle;
    return SHM_OK;
}

static const char *text(int property, SstHandle h) {
    const char *t = h ? S.get_sstr(property, h) : NULL;
    return t ? t : "";
}

/* If `h` is an error object, reports and frees it. */
static int take_error(SstHandle h, const char *what, char *err, size_t cap) {
    if (!h || S.get(P_IS_ERROR, h) <= 0) return SHM_OK;
    const char *message = text(P_ERROR_TEXT, h);
    fail(err, cap, SHM_E_SDK, "%s: %s", what, *message ? message : "library error");
    S.del(h);
    return SHM_E_SDK;
}

/* ---- Hierarchy ---------------------------------------------------------- */

/* An enumeration of children. da_scan frees an exhausted iterator itself. */
typedef struct { SstHandle it; } Children;

static int children_begin(Children *c, int property, SstHandle parent, char *err, size_t cap) {
    c->it = S.iterate(property, parent);
    int rc = take_error(c->it, "cannot enumerate hierarchy", err, cap);
    if (rc) c->it = 0;
    return rc;
}

static int children_next(Children *c, SstHandle *object, char *err, size_t cap) {
    *object = 0;
    if (!c->it) return SHM_OK;
    SstHandle h = S.scan(c->it);
    if (!h) {
        c->it = 0;
        return SHM_OK;
    }
    /* Children belong to the session; only an error result is ours to free. */
    int rc = take_error(h, "cannot scan hierarchy", err, cap);
    if (!rc) *object = h;
    return rc;
}

static void children_end(Children *c) {
    if (c->it) S.del(c->it);
    c->it = 0;
}

/* The type kind of a variable, or a negative number for a scope. */
static int variable_kind(SstHandle object) {
    return S.get(P_TYPE_KIND, S.handle(P_TYPE, object));
}

/* Whether the library lists anything inside `object`. */
static int has_children(SstHandle object) {
    static const int lists[] = {P_CHILD_SCOPES, P_CHILD_VARS};
    for (size_t i = 0; i < sizeof lists / sizeof *lists; ++i) {
        SstHandle it = S.iterate(lists[i], object);
        if (!it) continue;
        if (S.get(P_IS_ERROR, it) > 0) {
            S.del(it);
            continue;
        }
        /* da_scan frees an exhausted iterator itself. */
        SstHandle first = S.scan(it);
        if (!first) continue;
        S.del(it);
        if (S.get(P_IS_ERROR, first) > 0) {
            S.del(first);
            continue;
        }
        return 1;
    }
    return 0;
}

/* Whether a variable of type kind `kind` is one whose value cannot be read
 * but which the library lists other variables inside: a structure with its
 * fields, for one. Such a variable is walked as a scope, so that what is
 * inside it can be reached and read. ondas does this for type kind 8, and
 * names each member `variable[member]`; here any kind without a value of
 * its own counts, and a member keeps its own name inside the scope. */
static int is_composite(SstHandle object, int kind) {
    if (kind == TK_EVENT || kind == TK_BITS || kind == TK_BITS_ARRAY || kind == TK_REAL ||
        kind == TK_STRING)
        return 0;
    /* An assertion's counters are not signals of the design. It stays a
     * variable that cannot be read. */
    if (kind == TK_ASSERTION) return 0;
    return has_children(object);
}

/* The handles of the variables one scope's first enumeration gave. */
typedef struct { SstHandle *at; size_t len, cap; } Seen;

static int seen_add(Seen *s, SstHandle h, char *err, size_t cap) {
    if (s->len == s->cap) {
        size_t room = s->cap ? 2 * s->cap : 8;
        SstHandle *grown = realloc(s->at, room * sizeof *grown);
        if (!grown) return fail(err, cap, SHM_E_SDK, "out of memory");
        s->at = grown;
        s->cap = room;
    }
    s->at[s->len++] = h;
    return SHM_OK;
}

static int seen_has(const Seen *s, SstHandle h) {
    for (size_t i = 0; i < s->len; ++i)
        if (s->at[i] == h) return 1;
    return 0;
}

/* The names of one walk, NUL terminated back to back in one growing buffer.
 * A level of the walk holds offsets, not name buffers, so the stack used per
 * level is small and names have no length limit. A pointer into the buffer
 * is valid only until the next add. */
typedef struct { char *buf; size_t len, cap; } Names;
#define NO_NAME SIZE_MAX

static int names_reserve(Names *n, size_t more, char *err, size_t cap) {
    if (n->cap - n->len >= more) return SHM_OK;
    size_t room = n->cap ? n->cap : 256;
    while (room - n->len < more) room *= 2;
    char *grown = realloc(n->buf, room);
    if (!grown) return fail(err, cap, SHM_E_SDK, "out of memory");
    n->buf = grown;
    n->cap = room;
    return SHM_OK;
}

/* Appends `s`, which must not point into the buffer; *at is its offset. */
static int names_add(Names *n, const char *s, size_t *at, char *err, size_t cap) {
    const size_t k = strlen(s) + 1;
    int rc = names_reserve(n, k, err, cap);
    if (rc) return rc;
    *at = n->len;
    memcpy(n->buf + n->len, s, k);
    n->len += k;
    return SHM_OK;
}

/* Appends `array[raw]`, both given as offsets. */
static int names_add_element(Names *n, size_t array, size_t raw, size_t *at, char *err,
                             size_t cap) {
    const size_t k = strlen(n->buf + array) + strlen(n->buf + raw) + 3;
    int rc = names_reserve(n, k, err, cap);
    if (rc) return rc;
    *at = n->len;
    snprintf(n->buf + n->len, k, "%s[%s]", n->buf + array, n->buf + raw);
    n->len += k;
    return SHM_OK;
}

/* Names a child scope as ondas does: inside a transparent scope array
 * `array`, a scope is `array[raw]`; a VHDL top architecture with an empty
 * name is named from its definition `lib.entity(arch)` as `entity(arch)`. */
static int scope_name(Names *n, SstHandle scope, int kind, size_t raw, size_t array, size_t *out,
                      char *err, size_t cap) {
    if (array != NO_NAME) return names_add_element(n, array, raw, out, err, cap);
    if (!n->buf[raw] && kind == SCOPE_ARCHITECTURE && S.get(P_LANGUAGE, scope) == LANG_VHDL) {
        const char *definition = text(P_NAME, S.handle(P_DEFINITION, scope));
        const char *dot = strchr(definition, '.');
        if (!dot) return fail(err, cap, SHM_E_SDK, "missing VHDL top definition");
        return names_add(n, dot + 1, out, err, cap);
    }
    *out = raw;
    return SHM_OK;
}

/* Filter: may a child with library name `raw` (inside scope array `array`,
 * else NULL) be of interest? 0 skips it without classifying it.
 * Visitor: returns < 0 on error, 0 to continue, 1 to stop. */
typedef int (*Filter)(void *ctx, const char *raw, const char *array);
typedef int (*Visit)(void *ctx, SstHandle object, const char *name, int is_scope, char *err,
                     size_t cap);
typedef struct {
    Filter filter; /* may be NULL */
    Visit visit;
    void *ctx;
    Names *names;
    char *err;
    size_t cap;
} Walk;

/* Visits the immediate children of `parent`. Scopes are named as ondas names
 * them. Scope arrays (kind 10) are transparent: their children are visited in
 * place. `array` is the offset of the enclosing scope array's name.
 *
 * A variable that is made of others (see is_composite) is visited as a
 * scope, and its members when that scope is walked.
 *
 * The library lists some variables in both enumerations of a scope. Such a
 * variable is visited once, where the first enumeration gives it. */
static int walk(Walk *w, SstHandle parent, size_t array) {
    Names *n = w->names;
    const size_t mark = n->len;
    size_t raw, name;
    Children c;
    SstHandle child;
    Seen seen = {0};
    int rc = children_begin(&c, P_CHILD_SCOPES, parent, w->err, w->cap);
    while (!rc && !(rc = children_next(&c, &child, w->err, w->cap)) && child) {
        n->len = mark;
        if ((rc = names_add(n, text(P_NAME, child), &raw, w->err, w->cap))) break;
        const int var_kind = variable_kind(child);
        if (var_kind >= 0 && (rc = seen_add(&seen, child, w->err, w->cap))) break;
        /* An empty name (a VHDL top) skips the filter; scope_name names it. */
        if (w->filter && n->buf[raw] &&
            !w->filter(w->ctx, n->buf + raw, array == NO_NAME ? NULL : n->buf + array))
            continue;
        if (var_kind >= 0) {
            rc = w->visit(w->ctx, child, n->buf + raw, is_composite(child, var_kind), w->err,
                          w->cap);
            continue;
        }
        const int kind = S.get(P_SCOPE_KIND, child);
        if (kind == SCOPE_ARRAY) rc = walk(w, child, raw);
        else if (!(rc = scope_name(n, child, kind, raw, array, &name, w->err, w->cap)))
            rc = w->visit(w->ctx, child, n->buf + name, 1, w->err, w->cap);
    }
    children_end(&c);
    n->len = mark;
    if (rc) {
        free(seen.at);
        return rc;
    }
    rc = children_begin(&c, P_CHILD_VARS, parent, w->err, w->cap);
    while (!rc && !(rc = children_next(&c, &child, w->err, w->cap)) && child) {
        if (seen_has(&seen, child)) continue;
        n->len = mark;
        if ((rc = names_add(n, text(P_NAME, child), &raw, w->err, w->cap))) break;
        if (w->filter && !w->filter(w->ctx, n->buf + raw, NULL)) continue;
        rc = w->visit(w->ctx, child, n->buf + raw, is_composite(child, variable_kind(child)),
                      w->err, w->cap);
    }
    children_end(&c);
    free(seen.at);
    n->len = mark;
    return rc;
}

/* Could `raw` (child of a scope array `array`, or of a plain scope) carry the
 * name `want`, or contain it through a transparent scope array? */
static int may_name(const char *want, const char *array, const char *raw) {
    size_t n = strlen(raw);
    if (strncmp(want, raw, n) == 0 && (want[n] == 0 || want[n] == '[')) return 1;
    if (!array) return 0;
    size_t a = strlen(array);
    return strncmp(want, array, a) == 0 && want[a] == '[' && strncmp(want + a + 1, raw, n) == 0 &&
           want[a + 1 + n] == ']' && want[a + 2 + n] == 0;
}

typedef struct {
    const char *want;
    int wrong_kind;
    SstHandle found;
} Find;

static int find_filter(void *ctx, const char *raw, const char *array) {
    return may_name(((Find *)ctx)->want, array, raw);
}

static int find_visit(void *ctx, SstHandle object, const char *name, int is_scope, char *err,
                      size_t cap) {
    (void)err, (void)cap;
    Find *f = ctx;
    if (strcmp(name, f->want) != 0) return 0;
    if (!is_scope) {
        f->wrong_kind = 1;
        return 0;
    }
    f->found = object;
    return 1;
}

/* Finds the scope named by `components`, one level at a time. */
static int find_scope(Names *names, const char *const *components, size_t count, SstHandle *scope,
                      size_t *failed_at, char *err, size_t cap) {
    *scope = session;
    for (size_t i = 0; i < count; ++i) {
        Find f = {components[i], 0, 0};
        Walk w = {find_filter, find_visit, &f, names, err, cap};
        int rc = walk(&w, *scope, NO_NAME);
        if (rc >= 0 && !f.found)
            rc = f.wrong_kind ? fail(err, cap, SHM_E_NOT_SCOPE, "'%s' is a variable", f.want)
                              : fail(err, cap, SHM_E_NOT_FOUND, "'%s' not found", f.want);
        if (rc < 0) {
            *failed_at = i;
            return rc;
        }
        *scope = f.found;
    }
    return SHM_OK;
}

/* Big-endian left index of a ranged type. The raw bytes may contain NUL, so
 * their count comes from the index type, never from strlen. */
static int index_left(SstHandle type, int64_t *left, char *err, size_t cap) {
    int bits = 0;
    if (S.get_int(P_RAW_BITS, S.handle(P_INDEX_TYPE, type), &bits) < 0 ||
        (bits != 32 && bits != 64))
        return fail(err, cap, SHM_E_SDK, "unsupported declaration index representation");
    const char *bytes = S.get_sstr(P_INDEX_LEFT, type);
    if (!bytes) return fail(err, cap, SHM_E_SDK, "cannot read declaration index");
    uint64_t value = 0;
    for (int i = 0; i < bits / 8; ++i) value = (value << 8) | (unsigned char)bytes[i];
    *left = bits == 32 ? (int64_t)(int32_t)(uint32_t)value : (int64_t)value;
    return SHM_OK;
}

/* Declaration info for a variable, as ondas's describe_variable(). */
static int describe(SstHandle var, shm_var *out, char *err, size_t cap) {
    memset(out, 0, sizeof *out);
    out->handle = var;
    const SstHandle type = S.handle(P_TYPE, var);
    const int kind = S.get(P_TYPE_KIND, type);
    out->type_kind = kind;
    int width = 0;
    const int bits = kind == TK_BITS || kind == TK_BITS_ARRAY;
    if (bits && S.get_int(P_TYPE_WIDTH, type, &width) >= 0 && width > 0) {
        out->encoding = (uint32_t)width <= SHM_MAX_WIDTH ? SHM_ENC_BITS : SHM_ENC_TOO_WIDE;
        out->width = (uint32_t)width;
        if (S.handle(P_INDEX_TYPE, type) && S.get(P_RANGE_GUARD, type) == 0) {
            int count = 0;
            if (S.get_int(P_ARRAY_COUNT, type, &count) < 0 || count <= 0)
                return fail(err, cap, SHM_E_SDK, "invalid array size");
            /* A signed integer is stored as an array but has no declared range. */
            if (S.get(P_HAS_RANGE, type) > 0 || S.get(P_LANGUAGE, var) == LANG_VHDL) {
                int64_t left = 0;
                int rc = index_left(type, &left, err, cap);
                if (rc) return rc;
                const int64_t offset = S.get(P_ASCENDING, type) > 0 ? count - 1 : 1 - count;
                if (__builtin_add_overflow(left, offset, &out->lsb))
                    return fail(err, cap, SHM_E_SDK, "declaration index overflow");
                out->msb = left;
                out->has_range = 1;
            }
        }
    } else if (bits) out->encoding = SHM_ENC_NO_WIDTH;
    else if (kind == TK_REAL) out->encoding = SHM_ENC_REAL;
    else if (kind == TK_STRING) out->encoding = SHM_ENC_STRING;
    else if (kind == TK_EVENT) out->encoding = SHM_ENC_EVENT;
    return SHM_OK;
}

/* ---- Session ------------------------------------------------------------ */

typedef struct { unsigned long number; char *name; } Component;

static int by_number(const void *a, const void *b) {
    const Component *x = a, *y = b;
    return (x->number > y->number) - (x->number < y->number);
}

/* Joins one numbered .trn to the open session (ondas's directory rule). */
static int join(const char *file, int base, char *err, size_t cap) {
    SstHandle h = 0;
    int status = S.open_file(file, &h, NULL, NULL);
    if (base) {
        if (status == 0 && h) {
            session = h;
            return SHM_OK;
        }
        /* The unnumbered .trn may be left over from an older run while the
         * numbered ones are current: open via the directory, then retry. */
        if (h) S.close(h);
        return -1;
    }
    if (h && h != session) S.close(h);
    /* -140 (no matching design): a leftover .trn of another design. */
    if (status == -140 && !h) return SHM_OK;
    if (status != 0 || h != session)
        return fail(err, cap, SHM_E_SDK, "cannot join %s to the dump (status %d)", file, status);
    return SHM_OK;
}

/* A dump directory holds one `<stem>.dsn`, a base `<stem>.trn` and optional
 * `<stem>-<n>.trn` components; all join one shared session handle. */
static int open_directory(const char *dir, char *err, size_t cap) {
    DIR *d = opendir(dir);
    if (!d) return fail(err, cap, SHM_E_SDK, "cannot read %s: %s", dir, strerror(errno));
    char stem[PATH_CAP] = "";
    Component *parts = NULL;
    size_t count = 0, room = 0;
    int rc = SHM_OK;
    for (struct dirent *e; !rc && (e = readdir(d));) {
        size_t n = strlen(e->d_name);
        if (n > 4 && strcmp(e->d_name + n - 4, ".dsn") == 0) {
            if (*stem) rc = fail(err, cap, SHM_E_SDK, "%s has more than one .dsn", dir);
            else snprintf(stem, sizeof stem, "%.*s", (int)(n - 4), e->d_name);
        } else if (n > 4 && strcmp(e->d_name + n - 4, ".trn") == 0) {
            if (count == room) {
                room = room ? 2 * room : 8;
                Component *grown = realloc(parts, room * sizeof *parts);
                if (!grown) {
                    rc = fail(err, cap, SHM_E_SDK, "out of memory");
                    break;
                }
                parts = grown;
            }
            if (!(parts[count].name = strdup(e->d_name))) rc = fail(err, cap, SHM_E_SDK, "out of memory");
            else ++count;
        }
    }
    closedir(d);
    if (!rc && !*stem) rc = fail(err, cap, SHM_E_SDK, "%s has no .dsn file", dir);
    /* Number the components: base 0, `<stem>-<n>` n > 0. */
    const size_t s = strlen(stem);
    for (size_t i = 0; !rc && i < count; ++i) {
        const char *name = parts[i].name;
        const size_t n = strlen(name) - 4;
        char *end = NULL;
        if (n == s && strncmp(name, stem, s) == 0) parts[i].number = 0;
        else if (n > s + 1 && strncmp(name, stem, s) == 0 && name[s] == '-' && name[s + 1] >= '0' &&
                 name[s + 1] <= '9' && (parts[i].number = strtoul(name + s + 1, &end, 10)) > 0 &&
                 end == name + n)
            ;
        else rc = fail(err, cap, SHM_E_SDK, "unexpected transition file %s in %s", name, dir);
    }
    if (!rc && count) qsort(parts, count, sizeof *parts, by_number);
    if (!rc && (count == 0 || parts[0].number != 0))
        rc = fail(err, cap, SHM_E_SDK, "%s has no %s.trn", dir, stem);
    for (size_t i = 1; !rc && i < count; ++i)
        if (parts[i].number == parts[i - 1].number)
            rc = fail(err, cap, SHM_E_SDK, "duplicate transition file number in %s", dir);
    char file[PATH_CAP];
    for (size_t i = 0; !rc && i < count; ++i) {
        if (snprintf(file, sizeof file, "%s/%s", dir, parts[i].name) >= (int)sizeof file) {
            rc = fail(err, cap, SHM_E_SDK, "path too long");
            break;
        }
        if (i == 0 && join(file, 1, err, cap)) {
            int status = S.open_file(dir, &session, NULL, NULL);
            if (status != 0 || !session) {
                session = 0;
                rc = fail(err, cap, SHM_E_SDK, "cannot open %s (status %d)", dir, status);
                break;
            }
            rc = join(file, 0, err, cap);
        } else if (i > 0) rc = join(file, 0, err, cap);
    }
    for (size_t i = 0; i < count; ++i) free(parts[i].name);
    free(parts);
    if (rc && session) {
        S.close(session);
        session = 0;
    }
    return rc;
}

int shm_open(const char *path, char *err, size_t cap) {
    if (session) return fail(err, cap, SHM_E_BUSY, "an SHM session is already open in this process");
    int rc = load_library(err, cap);
    if (rc) return rc;
    struct stat st;
    if (stat(path, &st) != 0) return fail(err, cap, SHM_E_SDK, "cannot access %s: %s", path, strerror(errno));
    if (S_ISDIR(st.st_mode)) return open_directory(path, err, cap);
    SstHandle h = 0;
    int status = S.open_file(path, &h, NULL, NULL);
    if (status != 0 || !h) {
        if (h) S.close(h);
        return fail(err, cap, SHM_E_SDK, "cannot open %s (status %d)", path, status);
    }
    session = h;
    return SHM_OK;
}

int shm_close(char *err, size_t cap) {
    if (!session) return SHM_OK;
    int status = S.close(session);
    session = 0;
    return status ? fail(err, cap, SHM_E_SDK, "drClose returned %d", status) : SHM_OK;
}

int shm_meta(uint64_t *first, uint64_t *last, int32_t *exponent, char *err, size_t cap) {
    if (!session) return fail(err, cap, SHM_E_SDK, "no open session");
    SstTime a = {0, 0}, b = {0, 0};
    if (S.get_xvalseq(P_FIRST_TIME, session, &a) < 0 || S.get_xvalseq(P_LAST_TIME, session, &b) < 0)
        return fail(err, cap, SHM_E_SDK, "cannot read the dump's time span");
    int e = 0;
    if (S.get_int(P_TIMESCALE, S.handle(P_TIME_UNIT, (SstHandle)1), &e) < 0)
        return fail(err, cap, SHM_E_SDK, "cannot read the dump's timescale");
    *first = a.tick;
    *last = b.tick;
    *exponent = e;
    return SHM_OK;
}

typedef struct {
    shm_walk_fn fn;
    void *ctx;
    Walk *walk;
    /* Scopes open. A walk that goes deeper than MAX_DEPTH is stopped: the
     * library is listing something inside itself. */
    unsigned depth;
} Tree;
#define MAX_DEPTH 1000u

/* Reports a child, and descends into a scope in place: one enumeration per
 * scope, and the child's handle is passed down, never looked up again. */
static int tree_visit(void *ctx, SstHandle object, const char *name, int is_scope, char *err,
                      size_t cap) {
    Tree *t = ctx;
    if (!is_scope) return t->fn(t->ctx, SHM_EVENT_VAR, name, object) == SHM_WALK_STOP;
    const int control = t->fn(t->ctx, SHM_EVENT_ENTER, name, 0);
    if (control == SHM_WALK_STOP) return 1;
    if (control != SHM_WALK_SKIP) {
        if (t->depth >= MAX_DEPTH)
            return fail(err, cap, SHM_E_SDK, "the hierarchy is more than %u scopes deep at '%s'",
                        MAX_DEPTH, name ? name : "");
        ++t->depth;
        int rc = walk(t->walk, object, NO_NAME);
        --t->depth;
        if (rc) return rc;
    }
    return t->fn(t->ctx, SHM_EVENT_LEAVE, NULL, 0) == SHM_WALK_STOP;
}

int shm_walk(const char *const *components, size_t count, shm_walk_fn fn, void *ctx,
             size_t *failed_at, char *err, size_t cap) {
    if (!session) return fail(err, cap, SHM_E_SDK, "no open session");
    Names names = {0};
    SstHandle scope;
    int rc = find_scope(&names, components, count, &scope, failed_at, err, cap);
    if (!rc) {
        Tree t = {fn, ctx, NULL, 0};
        Walk w = {NULL, tree_visit, &t, &names, err, cap};
        t.walk = &w;
        rc = walk(&w, scope, NO_NAME);
    }
    free(names.buf);
    return rc < 0 ? rc : SHM_OK;
}

int shm_members(uint64_t handle, shm_walk_fn fn, void *ctx, char *err, size_t cap) {
    if (!session) return fail(err, cap, SHM_E_SDK, "no open session");
    Names names = {0};
    Tree t = {fn, ctx, NULL, 0};
    Walk w = {NULL, tree_visit, &t, &names, err, cap};
    t.walk = &w;
    /* The two enumerations ondas runs on a composite variable. */
    int rc = walk(&w, (SstHandle)handle, NO_NAME);
    free(names.buf);
    return rc < 0 ? rc : SHM_OK;
}

int shm_describe(uint64_t handle, shm_var *out, char *err, size_t cap) {
    if (!session) return fail(err, cap, SHM_E_SDK, "no open session");
    return describe(handle, out, err, cap);
}

int shm_identity(uint64_t handle, uint64_t *key, char *err, size_t cap) {
    *key = 0;
    if (!session) return fail(err, cap, SHM_E_SDK, "no open session");
    if (S.get_xref) *key = (uint64_t)S.get_xref(P_IDENTITY, (SstHandle)handle);
    return SHM_OK;
}

/* ---- Values ------------------------------------------------------------- */

struct shm_cursor {
    SstHandle var, it;
    SstTime current;
    uint64_t to;
    int32_t encoding;
    uint32_t width;
    int done;
};

int shm_cursor_open(const shm_var *var, uint64_t from, uint64_t to, shm_cursor **out, char *err,
                    size_t cap) {
    *out = NULL;
    if (!session) return fail(err, cap, SHM_E_SDK, "no open session");
    if (var->encoding != SHM_ENC_BITS && var->encoding != SHM_ENC_REAL &&
        var->encoding != SHM_ENC_EVENT)
        return fail(err, cap, SHM_E_UNSUPPORTED, "value kind %d cannot be read", var->encoding);
    shm_cursor *c = calloc(1, sizeof *c);
    if (!c) return fail(err, cap, SHM_E_SDK, "out of memory");
    *c = (shm_cursor){.var = var->handle, .to = to, .encoding = var->encoding, .width = var->width};

    /* Anything but 1 is an error, as ondas checks. */
    SstHandle loaded = S.handle(P_LOAD, c->var);
    if (loaded != 1) {
        int rc = take_error(loaded, "cannot load history", err, cap);
        free(c);
        return rc ? rc : fail(err, cap, SHM_E_SDK, "cannot load history");
    }
    /* Created as ondas does. */
    c->it = S.handle_pl(P_CREATE, c->var, P_ARG_1B3, 1, P_END_LIST);
    int rc = take_error(c->it, "cannot create value cursor", err, cap);
    if (!rc && !c->it) rc = fail(err, cap, SHM_E_SDK, "cannot create value cursor");
    if (rc) {
        c->it = 0;
        shm_cursor_close(c, NULL, 0);
        return rc;
    }
    if (from > 0) {
        /* Seek as ondas does. ondas expects the current record to be at or
         * before the tick sought, so the first record read may be earlier
         * than `from`. ondas treats a result of 0 as nothing to read. Here 0
         * is ignored and reading starts at the cursor's position. */
        const SstTime at = {from, UINT64_MAX};
        SstHandle sought = S.handle_pl(P_ADVANCE, c->it, P_POSITION, at, P_END_LIST);
        /* REVISIT: should a result of 0 end the cursor, as it does in ondas?
         * Nothing shows where the cursor is left when the seek returns 0. */
        if (sought > 1) {
            rc = take_error(sought, "cannot seek", err, cap);
            if (!rc) rc = fail(err, cap, SHM_E_SDK, "invalid seek result");
        }
    }
    if (!rc && S.get_xvalseq(P_CURRENT_TIME, c->it, &c->current) < 0)
        rc = fail(err, cap, SHM_E_SDK, "cannot read record time");
    if (rc) {
        shm_cursor_close(c, NULL, 0);
        return rc;
    }
    c->done = from > to || c->current.tick > to;
    *out = c;
    return SHM_OK;
}

/* Library calls per record: state, value (not for events or skipped
 * records), next time, advance. A record's time is the P_NEXT_TIME read
 * before advancing to it. The first record's is read in shm_cursor_open. */
int shm_cursor_read(shm_cursor *c, uint64_t *ticks, void *values, size_t max, size_t *count,
                    int *done, char *err, size_t cap) {
    unsigned char *bytes = values;
    double *reals = values;
    const uint32_t width = c->width;
    size_t n = 0;
    int rc = SHM_OK;
    while (!c->done && n < max) {
        const int state = S.get(P_STATE, c->it);
        /* REVISIT: every record with a negative state is skipped. ondas skips
         * only those before the first available record and fails on a later
         * one. Decide which is wanted. */
        int emit = state >= 0;
        if (emit && c->encoding == SHM_ENC_EVENT) {
            if (state != STATE_EVENT && state != STATE_EVENT_SKIP) {
                rc = fail(err, cap, SHM_E_SDK, "unsupported event state %d", state);
                break;
            }
            emit = state == STATE_EVENT;
        }
        if (emit) {
            if (c->encoding == SHM_ENC_BITS) {
                /* Copy by declared width; length must equal the width, as ondas checks. */
                const char *raw = S.get_sstr(P_VALUE_TEXT, c->it);
                unsigned char *out = bytes + n * width;
                uint32_t i = 0;
                if (raw)
                    for (; i < width && raw[i]; ++i) out[i] = (unsigned char)raw[i];
                if (!raw || i < width || raw[width]) {
                    rc = fail(err, cap, SHM_E_SDK, "value at tick %llu disagrees with width %u",
                              (unsigned long long)c->current.tick, width);
                    break;
                }
            } else if (c->encoding == SHM_ENC_REAL && S.get_real(P_REAL, c->it, &reals[n]) < 0) {
                rc = fail(err, cap, SHM_E_SDK, "cannot read real value");
                break;
            }
            ticks[n++] = c->current.tick;
        }
        SstTime next;
        if (S.get_xvalseq(P_NEXT_TIME, c->it, &next) < 0) {
            rc = fail(err, cap, SHM_E_SDK, "cannot read next record time");
            break;
        }
        /* ondas stops when the next sequence is UINT64_MAX. */
        if (next.sequence == UINT64_MAX || next.tick > c->to) {
            c->done = 1;
            break;
        }
        const SstHandle moved = S.handle(P_ADVANCE, c->it); /* 0 or 1, as ondas requires */
        if (moved > 1) {
            rc = take_error(moved, "cannot advance", err, cap);
            if (!rc) rc = fail(err, cap, SHM_E_SDK, "invalid advance result");
            break;
        }
        if (!moved) {
            c->done = 1;
            break;
        }
        c->current = next;
    }
    /* Records already stored are lost with the error: do not read them again. */
    if (rc && n) c->done = 1;
    *count = n;
    *done = c->done;
    return rc;
}

int shm_cursor_close(shm_cursor *c, char *err, size_t cap) {
    if (!c) return SHM_OK;
    if (c->it) S.del(c->it);
    /* ondas deletes any result other than 0 or 1. */
    SstHandle h = S.handle(P_UNLOAD, c->var);
    free(c);
    if (h <= 1) return SHM_OK;
    int rc = take_error(h, "cannot unload history", err, cap);
    if (!rc) S.del(h);
    return rc;
}
