/* C shim over libsst2. Functions return SHM_OK (0) or a negative SHM_E* code
 * and write a message to err on failure.
 */
#ifndef FSTTY_SHM_SHIM_H
#define FSTTY_SHM_SHIM_H
#include <stddef.h>
#include <stdint.h>

enum {
    SHM_OK = 0,
    SHM_E_SDK = -1,       /* library or dump error */
    SHM_E_NOT_FOUND = -2, /* a path component was not found; see failed_at */
    SHM_E_LIBRARY = -3,   /* libsst2 could not be loaded */
    SHM_E_BUSY = -4,      /* a session is already open */
    SHM_E_NOT_SCOPE = -5, /* a path component names a variable, not a scope */
    SHM_E_UNSUPPORTED = -6, /* the variable's value kind cannot be read */
};

enum {
    SHM_ENC_UNSUPPORTED = 0,
    SHM_ENC_BITS = 1,   /* `width` bytes per record, one char per bit */
    SHM_ENC_REAL = 2,   /* one double per record */
    SHM_ENC_STRING = 3, /* declared but not readable by this shim */
    SHM_ENC_EVENT = 4,  /* no value bytes; one record per event occurrence */
    SHM_ENC_TOO_WIDE = 5, /* bits wider than SHM_MAX_WIDTH; `width` is set but not readable */
    SHM_ENC_NO_WIDTH = 6, /* a bits kind for which the library gave no positive width */
};

/* The widest bits variable the shim reads. The width sizes the reader's value
 * buffer, so a larger one is reported as SHM_ENC_TOO_WIDE instead. */
#define SHM_MAX_WIDTH (1u << 24)

typedef struct {
    uint64_t handle;    /* library handle, owned by the session */
    int32_t encoding;   /* SHM_ENC_* */
    uint32_t width;     /* bits, for SHM_ENC_BITS; else 0 */
    int32_t has_range;  /* msb/lsb are valid */
    int64_t msb, lsb;
    int32_t type_kind;  /* raw type kind (property 0x173), as describe() read it */
} shm_var;
/* Must match the size assertion on ShmVar in src/ffi.rs. */
_Static_assert(sizeof(shm_var) == 48, "shm_var layout");

int shm_open(const char *path, char *err, size_t cap);
int shm_close(char *err, size_t cap);
int shm_meta(uint64_t *first, uint64_t *last, int32_t *exponent, char *err, size_t cap);

/* A variable whose value cannot be read as one, but which the library
 * lists other variables inside, is a scope to the walk below: ENTER with
 * its name, its members, LEAVE. A structure with its fields is one. Such a
 * variable can be named as a component of a path too. A variable the
 * library lists twice in a scope is given once. */

/* Walks the subtree of the scope named by `components` (count 0: the whole
 * dump) in one descent: ENTER(name) for a child scope, its contents, then
 * LEAVE (name NULL); VAR(name, handle) for a variable.
 * `fn` returns SHM_WALK_CONTINUE,
 * SHM_WALK_SKIP (on ENTER: do not descend; LEAVE still follows) or
 * SHM_WALK_STOP (end the walk; no further event). Names
 * passed to `fn` are valid only during the call. A stopped walk
 * returns SHM_OK. On SHM_E_NOT_FOUND or SHM_E_NOT_SCOPE, *failed_at is the
 * index of the component. */
enum { SHM_EVENT_ENTER = 0, SHM_EVENT_VAR = 1, SHM_EVENT_LEAVE = 2 };
enum { SHM_WALK_CONTINUE = 0, SHM_WALK_SKIP = 1, SHM_WALK_STOP = 2 };
typedef int (*shm_walk_fn)(void *ctx, int event, const char *name, uint64_t handle);
int shm_walk(const char *const *components, size_t count, shm_walk_fn fn, void *ctx,
             size_t *failed_at, char *err, size_t cap);

/* Declaration info of the variable `handle` (from shm_walk). */
int shm_describe(uint64_t handle, shm_var *out, char *err, size_t cap);

/* Walks what the library lists inside the variable `handle` (from
 * shm_walk), with the events and replies of shm_walk. ondas lists the
 * members of a composite variable (type kind 8) this way and names each
 * `variable[member]`; the names passed to `fn` here are the members' own.
 * A variable with nothing inside gives no event. */
int shm_members(uint64_t handle, shm_walk_fn fn, void *ctx, char *err, size_t cap);

/* The identity of the history that the variable `handle` (from shm_walk)
 * shows. Variables that show one signal, such as the two sides of a port,
 * have the same identity, so a caller can read the signal once. *key is 0
 * when the library does not say: it has no call for it, or gives none for
 * this variable. Then every variable has to be taken as a signal of its
 * own. */
int shm_identity(uint64_t handle, uint64_t *key, char *err, size_t cap);

/* A value cursor over one variable, from the last record at or before `from`
 * (its tick may be < from) through `to`. */
typedef struct shm_cursor shm_cursor;
int shm_cursor_open(const shm_var *var, uint64_t from, uint64_t to, shm_cursor **out,
                    char *err, size_t cap);
/* Fills up to `max` records: ticks[i], and values packed back to back
 * (`width` bytes each for bits, one double each for reals, nothing for
 * events). *count is the number produced; *done is 1 when no
 * further call will produce records. It may still be 0 when none remain; the
 * next call then gives count 0 and done 1. */
int shm_cursor_read(shm_cursor *cursor, uint64_t *ticks, void *values, size_t max,
                    size_t *count, int *done, char *err, size_t cap);
/* Frees the cursor and unloads the variable's history; always frees. */
int shm_cursor_close(shm_cursor *cursor, char *err, size_t cap);

#endif
