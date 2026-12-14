#include "mpi.h"
#include <float.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

#ifdef _WIN32
#include <io.h>
#define fsync _commit
#define lseek _lseeki64

static ssize_t pread(int fd, void *buf, size_t count, MPI_Offset offset) {
    MPI_Offset current_pos = _lseeki64(fd, 0, SEEK_CUR);
    _lseeki64(fd, offset, SEEK_SET);
    ssize_t bytes_read = read(fd, buf, (unsigned int)count);
    _lseeki64(fd, current_pos, SEEK_SET);
    return bytes_read;
}
static ssize_t pwrite(int fd, const void *buf, size_t count, MPI_Offset offset) {
    MPI_Offset current_pos = _lseeki64(fd, 0, SEEK_CUR);
    _lseeki64(fd, offset, SEEK_SET);
    ssize_t bytes_written = write(fd, buf, (unsigned int)count);
    _lseeki64(fd, current_pos, SEEK_SET);
    return bytes_written;
}
#endif

/* =========================================================================
 * Internal Helpers for Status & Memory
 * ========================================================================= */
#define HANDLE_OFFSET 4096

static int next_group_id = HANDLE_OFFSET;

/* --- Initialization state --- */
/* MPI_Initialized stays true after MPI_Finalize; MPI_Finalized becomes true only after MPI_Finalize. */
static int mpi_is_initialized = 0;
static int mpi_is_finalized = 0;
/* Thread support level. The stub is not thread compliant (MPI-5.0 Sec. 11.6.1: its state is unlocked
 * globals and blocking calls never yield to other threads), so per MPI-5.0 Sec. 11.2.1 it "must always
 * return provided = MPI_THREAD_SINGLE", whatever level is required. MPI_Init_thread and MPI_Query_thread
 * both use this one constant. */
#define MPI_STUB_THREAD_LEVEL MPI_THREAD_SINGLE

static void safe_memcpy(void *dst, const void *src, size_t size) {
    if (size > 0 && dst != NULL && src != NULL && dst != src) memmove(dst, src, size); 
}

/* --- Communicators --- */
#define MAX_COMM_IDS 65536

/* The virtual topology of a communicator: a Cartesian grid, a graph or a distributed
 * graph. Because every communicator has one process, each neighbour is rank 0 or
 * MPI_PROC_NULL. The stub still keeps the arrays the caller passed, because the query
 * functions (MPI_Cart_get, MPI_Graph_get, MPI_Dist_graph_neighbors) must return them. */
struct comm_topo {
    int kind;                         /* MPI_CART, MPI_GRAPH or MPI_DIST_GRAPH */
    int ndims;                        /* MPI_CART: every dims[d] is 1 */
    int *dims, *periods;
    int nnodes, nedges;               /* MPI_GRAPH: nnodes is 1 */
    int *index, *edges;
    int indegree, outdegree;          /* MPI_DIST_GRAPH: every neighbour is rank 0 */
    int *sources, *destinations;
    int weighted;
    int *sourceweights, *destweights; /* NULL when the graph is unweighted */
};
static struct comm_topo *comm_topos[MAX_COMM_IDS];
static int comm_active[MAX_COMM_IDS] = {0};
static int next_comm_id = HANDLE_OFFSET;

static void topo_free(struct comm_topo *t) {
    if (!t) return;
    free(t->dims); free(t->periods); free(t->index); free(t->edges);
    free(t->sources); free(t->destinations); free(t->sourceweights); free(t->destweights);
    free(t);
}

/* Copy n ints into a new array. *dst is NULL when n is 0. Returns 0 if malloc fails. */
static int copy_ints(int **dst, const int *src, int n) {
    *dst = NULL;
    if (n <= 0 || src == NULL) return 1;
    *dst = (int *)malloc((size_t)n * sizeof(int));
    if (!*dst) return 0;
    memcpy(*dst, src, (size_t)n * sizeof(int));
    return 1;
}

static struct comm_topo *topo_dup(const struct comm_topo *t) {
    struct comm_topo *c = (struct comm_topo *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    *c = *t;
    c->dims = c->periods = c->index = c->edges = NULL;
    c->sources = c->destinations = c->sourceweights = c->destweights = NULL;
    if (copy_ints(&c->dims, t->dims, t->ndims) && copy_ints(&c->periods, t->periods, t->ndims)
        && copy_ints(&c->index, t->index, t->nnodes) && copy_ints(&c->edges, t->edges, t->nedges)
        && copy_ints(&c->sources, t->sources, t->indegree)
        && copy_ints(&c->destinations, t->destinations, t->outdegree)
        && copy_ints(&c->sourceweights, t->sourceweights, t->indegree)
        && copy_ints(&c->destweights, t->destweights, t->outdegree))
        return c;
    topo_free(c);
    return NULL;
}

static int comm_index(MPI_Comm comm) {
    int cid = (int)(intptr_t)comm;
    return (cid >= 0 && cid < MAX_COMM_IDS) ? cid : -1;
}

/* MPI_COMM_WORLD, MPI_COMM_SELF, and every communicator created and not yet freed. */
static int comm_valid(MPI_Comm comm) {
    if (comm == MPI_COMM_WORLD || comm == MPI_COMM_SELF) return 1;
    int cid = comm_index(comm);
    return cid >= HANDLE_OFFSET && comm_active[cid];
}
#define CHECK_COMM(comm) do { if (!comm_valid(comm)) return MPI_ERR_COMM; } while (0)

/* The topology of comm, or NULL if comm has none. */
static const struct comm_topo *comm_topology(MPI_Comm comm) {
    int cid = comm_index(comm);
    return cid < 0 ? NULL : comm_topos[cid];
}

/* The topology of comm if it has the given kind, or NULL. */
static const struct comm_topo *comm_topology_of_kind(MPI_Comm comm, int kind) {
    const struct comm_topo *t = comm_topology(comm);
    return (t && t->kind == kind) ? t : NULL;
}

static void set_comm_topology(int cid, struct comm_topo *t) {
    topo_free(comm_topos[cid]);
    comm_topos[cid] = t;
}


/* Mark a free communicator id as active and return it, or return -1 if every id is in use. */
static int find_free_comm_id(void) {
    for (int i = 0; i < MAX_COMM_IDS; i++) {
        int id = next_comm_id++;
        if (next_comm_id >= MAX_COMM_IDS) next_comm_id = HANDLE_OFFSET;
        if (!comm_active[id]) { comm_active[id] = 1; set_comm_topology(id, NULL); return id; }
    }
    return -1;
}

/* The number of receive blocks (in-neighbours) and send blocks (out-neighbours) of a
 * neighbourhood collective on a communicator with topology t. A Cartesian grid has two
 * neighbours per dimension: first the one in the negative direction, then the one in the
 * positive direction. A graph process has one neighbour per edge. */
static void neighbor_counts(const struct comm_topo *t, int *nin, int *nout) {
    switch (t->kind) {
    case MPI_CART: *nin = *nout = 2 * t->ndims; break;
    case MPI_GRAPH: *nin = *nout = t->nnodes > 0 ? t->index[0] : 0; break;
    default: *nin = t->indegree; *nout = t->outdegree; break;
    }
}

/* The send block whose message arrives in receive block i, or -1 if none arrives.
 *
 * In a Cartesian grid, receive block 2d comes from the neighbour in the negative
 * direction of dimension d. That neighbour sent the message as its block 2d+1, towards
 * its positive direction, and vice versa. With one process the neighbour is the process
 * itself in a periodic dimension and MPI_PROC_NULL otherwise, so the blocks swap in
 * pairs, or receive nothing. (MPI-5.0, section 9.6.2, defines the Cartesian case by code
 * that sends block 2d to the negative neighbour and receives it in block 2d+1.)
 *
 * In a graph or distributed graph every edge joins rank 0 to itself, and the k-th message
 * to rank 0 matches the k-th receive from rank 0, so block i receives send block i. With
 * more in-edges than out-edges, the extra receive blocks get no message. */
static int neighbor_source_block(const struct comm_topo *t, int i, int nout) {
    if (t->kind == MPI_CART) return t->periods[i / 2] ? (i ^ 1) : -1;
    return i < nout ? i : -1;
}

static char *dup_string(const char *s) {
    size_t n = strlen(s) + 1;
    char *d = (char *)malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

/* --- Info objects --- */
/* An info object is a list of (key, value) strings. MPI-5.0 Chapter 10 requires an
 * implementation to keep every pair it is given, whether or not it recognizes the key, so
 * the stub stores them all, although it acts on none of them as a hint. A new key goes to
 * the end of the list, and MPI_Info_get_nthkey numbers the keys in that order.
 *
 * User info objects live in info_objs, and the handle of info_objs[i] is HANDLE_OFFSET + i.
 * A NULL entry is a free slot. MPI_INFO_ENV is the static object info_env. */
struct info_pair { char *key, *value; };
struct info_obj { int npairs, cap; struct info_pair *pairs; };
static struct info_obj **info_objs = NULL;
static int info_slots = 0;
static struct info_obj info_env = {0, 0, NULL};

/* Return the object behind handle info, or NULL if info is not a valid info object. */
static struct info_obj *info_lookup(MPI_Info info) {
    if (info == MPI_INFO_ENV) return &info_env;
    intptr_t i = (intptr_t)info - HANDLE_OFFSET;
    return (i >= 0 && i < info_slots) ? info_objs[i] : NULL;
}

/* Return the index of key in o, or -1. */
static int info_find(const struct info_obj *o, const char *key) {
    for (int i = 0; i < o->npairs; i++)
        if (strcmp(o->pairs[i].key, key) == 0) return i;
    return -1;
}

/* Check a key against MPI-5.0 Chapter 10: at most MPI_MAX_INFO_KEY - 1 characters. */
static int info_check_key(const char *key) {
    if (!key) return MPI_ERR_ARG;
    size_t n = strlen(key);
    return (n == 0 || n >= MPI_MAX_INFO_KEY) ? MPI_ERR_INFO_KEY : MPI_SUCCESS;
}

/* Give key the value value in o: replace the value of an existing key, or append a pair. */
static int info_put(struct info_obj *o, const char *key, const char *value) {
    char *v = dup_string(value);
    if (!v) return MPI_ERR_NO_MEM;
    int i = info_find(o, key);
    if (i >= 0) {
        free(o->pairs[i].value);
        o->pairs[i].value = v;
        return MPI_SUCCESS;
    }
    if (o->npairs == o->cap) {
        int cap = o->cap ? 2 * o->cap : 4;
        struct info_pair *p = (struct info_pair *)realloc(o->pairs, (size_t)cap * sizeof(*p));
        if (!p) { free(v); return MPI_ERR_NO_MEM; }
        o->pairs = p;
        o->cap = cap;
    }
    char *k = dup_string(key);
    if (!k) { free(v); return MPI_ERR_NO_MEM; }
    o->pairs[o->npairs].key = k;
    o->pairs[o->npairs].value = v;
    o->npairs++;
    return MPI_SUCCESS;
}

static void info_clear(struct info_obj *o) {
    for (int i = 0; i < o->npairs; i++) { free(o->pairs[i].key); free(o->pairs[i].value); }
    free(o->pairs);
    o->pairs = NULL;
    o->npairs = o->cap = 0;
}

/* Create an info object that holds the n pairs (keys[i], values[i]) and return its handle
 * in *info. */
static int info_new(MPI_Info *info, int n, const char *const keys[], const char *const values[]) {
    int slot = 0;
    while (slot < info_slots && info_objs[slot]) slot++;
    if (slot == info_slots) {
        int nslots = info_slots ? 2 * info_slots : 16;
        struct info_obj **p = (struct info_obj **)realloc(info_objs, (size_t)nslots * sizeof(*p));
        if (!p) return MPI_ERR_NO_MEM;
        for (int i = info_slots; i < nslots; i++) p[i] = NULL;
        info_objs = p;
        info_slots = nslots;
    }
    struct info_obj *o = (struct info_obj *)calloc(1, sizeof(*o));
    if (!o) return MPI_ERR_NO_MEM;
    for (int i = 0; i < n; i++) {
        int err = info_put(o, keys[i], values[i]);
        if (err != MPI_SUCCESS) { info_clear(o); free(o); return err; }
    }
    info_objs[slot] = o;
    *info = (MPI_Info)(intptr_t)(HANDLE_OFFSET + slot);
    return MPI_SUCCESS;
}

/* Return 1 if info is a valid info object in which key has the value value. */
static int info_value_is(MPI_Info info, const char *key, const char *value) {
    const struct info_obj *o = info_lookup(info);
    int i = o ? info_find(o, key) : -1;
    return i >= 0 && strcmp(o->pairs[i].value, value) == 0;
}

/* Fill o with the keys of MPI_INFO_ENV (MPI-5.0 Section 11.2.1) that the stub knows:
 * "command" and "argv" from the arguments of the program, and "maxprocs", which is
 * always 1. o must be empty. */
static int info_fill_env(struct info_obj *o, int argc, char *argv[]) {
    int err = info_put(o, "maxprocs", "1");
    if (err != MPI_SUCCESS || argc < 1 || !argv || !argv[0]) return err;
    err = info_put(o, "command", argv[0]);
    if (err != MPI_SUCCESS || argc < 2) return err;
    /* "argv" holds the arguments after the command, separated by spaces. */
    size_t len = 0;
    for (int i = 1; i < argc; i++) len += strlen(argv[i]) + 1;
    char *args = (char *)malloc(len);
    if (!args) return MPI_ERR_NO_MEM;
    args[0] = '\0';
    for (int i = 1; i < argc; i++) {
        if (i > 1) strcat(args, " ");
        strcat(args, argv[i]);
    }
    /* A value longer than MPI_MAX_INFO_VAL cannot be stored, so the key is left out. */
    if (strlen(args) <= MPI_MAX_INFO_VAL) err = info_put(o, "argv", args);
    free(args);
    return err;
}

/* The stub acts on no hint, so the hints in use are always none. MPI-5.0 asks the
 * *_get_info functions to return a new, empty info object in that case; the caller frees
 * it with MPI_Info_free. */
static int no_hints_in_use(MPI_Info *info_used) {
    if (!info_used) return MPI_ERR_ARG;
    return info_new(info_used, 0, NULL, NULL);
}

/* --- Object names --- */
/* Names set with MPI_Comm_set_name, MPI_Type_set_name and MPI_Win_set_name, keyed by the
 * kind of object and its handle. An object without an entry has its default name: the
 * name of the handle for a predefined object, and an empty string otherwise. Freeing an
 * object removes its entry, because the stub reuses communicator and datatype handles. */
enum object_kind { OBJ_COMM, OBJ_TYPE, OBJ_WIN, OBJ_FILE, OBJ_SESSION };
struct object_name { int kind; intptr_t handle; char name[MPI_MAX_OBJECT_NAME]; };
static struct object_name *object_names = NULL;
static int num_object_names = 0, object_names_cap = 0;

static struct object_name *find_object_name(int kind, intptr_t handle) {
    for (int i = 0; i < num_object_names; i++)
        if (object_names[i].kind == kind && object_names[i].handle == handle) return &object_names[i];
    return NULL;
}

/* Store name for the object. As MPI-5.0 Section 7.8 specifies, a name longer than
 * MPI_MAX_OBJECT_NAME - 1 characters is truncated, and trailing spaces are not part of it. */
static int set_object_name(int kind, intptr_t handle, const char *name) {
    if (!name) return MPI_ERR_ARG;
    struct object_name *e = find_object_name(kind, handle);
    if (!e) {
        if (num_object_names == object_names_cap) {
            int cap = object_names_cap ? 2 * object_names_cap : 16;
            struct object_name *p = (struct object_name *)realloc(object_names, (size_t)cap * sizeof(*p));
            if (!p) return MPI_ERR_NO_MEM;
            object_names = p;
            object_names_cap = cap;
        }
        e = &object_names[num_object_names++];
        e->kind = kind;
        e->handle = handle;
    }
    size_t n = strlen(name);
    if (n > MPI_MAX_OBJECT_NAME - 1) n = MPI_MAX_OBJECT_NAME - 1;
    while (n > 0 && name[n - 1] == ' ') n--;
    memcpy(e->name, name, n);
    e->name[n] = '\0';
    return MPI_SUCCESS;
}

static void drop_object_name(int kind, intptr_t handle) {
    struct object_name *e = find_object_name(kind, handle);
    if (e) *e = object_names[--num_object_names];
}

/* Copy the name of the object, or default_name if none was set, to name (which holds
 * MPI_MAX_OBJECT_NAME characters) and its length to *resultlen. */
static int get_object_name(int kind, intptr_t handle, const char *default_name, char *name, int *resultlen) {
    const struct object_name *e = find_object_name(kind, handle);
    const char *s = e ? e->name : default_name;
    if (name) strcpy(name, s);
    if (resultlen) *resultlen = (int)strlen(s);
    return MPI_SUCCESS;
}

/* The default name of a predefined datatype is the name of its handle, or NULL if type is
 * not predefined. */
#define TYPE_NAME(t) { t, #t }
static const struct { MPI_Datatype type; const char *name; } predefined_type_names[] = {
    TYPE_NAME(MPI_DATATYPE_NULL), TYPE_NAME(MPI_AINT), TYPE_NAME(MPI_COUNT), TYPE_NAME(MPI_OFFSET),
    TYPE_NAME(MPI_PACKED), TYPE_NAME(MPI_SHORT), TYPE_NAME(MPI_INT), TYPE_NAME(MPI_LONG),
    TYPE_NAME(MPI_LONG_LONG), TYPE_NAME(MPI_UNSIGNED_SHORT), TYPE_NAME(MPI_UNSIGNED),
    TYPE_NAME(MPI_UNSIGNED_LONG), TYPE_NAME(MPI_UNSIGNED_LONG_LONG), TYPE_NAME(MPI_FLOAT),
    TYPE_NAME(MPI_C_FLOAT_COMPLEX), TYPE_NAME(MPI_CXX_FLOAT_COMPLEX), TYPE_NAME(MPI_DOUBLE),
    TYPE_NAME(MPI_C_DOUBLE_COMPLEX), TYPE_NAME(MPI_CXX_DOUBLE_COMPLEX), TYPE_NAME(MPI_LOGICAL),
    TYPE_NAME(MPI_INTEGER), TYPE_NAME(MPI_REAL), TYPE_NAME(MPI_COMPLEX),
    TYPE_NAME(MPI_DOUBLE_PRECISION), TYPE_NAME(MPI_DOUBLE_COMPLEX), TYPE_NAME(MPI_CHARACTER),
    TYPE_NAME(MPI_LONG_DOUBLE), TYPE_NAME(MPI_C_LONG_DOUBLE_COMPLEX),
    TYPE_NAME(MPI_CXX_LONG_DOUBLE_COMPLEX), TYPE_NAME(MPI_FLOAT_INT), TYPE_NAME(MPI_DOUBLE_INT),
    TYPE_NAME(MPI_LONG_INT), TYPE_NAME(MPI_2INT), TYPE_NAME(MPI_SHORT_INT),
    TYPE_NAME(MPI_LONG_DOUBLE_INT), TYPE_NAME(MPI_2REAL), TYPE_NAME(MPI_2DOUBLE_PRECISION),
    TYPE_NAME(MPI_2INTEGER), TYPE_NAME(MPI_C_BOOL), TYPE_NAME(MPI_CXX_BOOL), TYPE_NAME(MPI_WCHAR),
    TYPE_NAME(MPI_INT8_T), TYPE_NAME(MPI_UINT8_T), TYPE_NAME(MPI_CHAR), TYPE_NAME(MPI_SIGNED_CHAR),
    TYPE_NAME(MPI_UNSIGNED_CHAR), TYPE_NAME(MPI_BYTE), TYPE_NAME(MPI_INT16_T),
    TYPE_NAME(MPI_UINT16_T), TYPE_NAME(MPI_INT32_T), TYPE_NAME(MPI_UINT32_T),
    TYPE_NAME(MPI_INT64_T), TYPE_NAME(MPI_UINT64_T), TYPE_NAME(MPI_LOGICAL1),
    TYPE_NAME(MPI_INTEGER1), TYPE_NAME(MPI_LOGICAL2), TYPE_NAME(MPI_INTEGER2), TYPE_NAME(MPI_REAL2),
    TYPE_NAME(MPI_LOGICAL4), TYPE_NAME(MPI_INTEGER4), TYPE_NAME(MPI_REAL4), TYPE_NAME(MPI_COMPLEX4),
    TYPE_NAME(MPI_LOGICAL8), TYPE_NAME(MPI_INTEGER8), TYPE_NAME(MPI_REAL8), TYPE_NAME(MPI_COMPLEX8),
    TYPE_NAME(MPI_LOGICAL16), TYPE_NAME(MPI_INTEGER16), TYPE_NAME(MPI_REAL16),
    TYPE_NAME(MPI_COMPLEX16), TYPE_NAME(MPI_COMPLEX32),
};
#undef TYPE_NAME

static const char *predefined_type_name(MPI_Datatype type) {
    for (size_t i = 0; i < sizeof(predefined_type_names) / sizeof(predefined_type_names[0]); i++)
        if (predefined_type_names[i].type == type) return predefined_type_names[i].name;
    return NULL;
}

/* --- Attribute caching --- */
/* Keyvals and attributes of communicators, datatypes and windows (MPI-5.0 Section 7.7).
 * The user keyval k is entry k - KEYVAL_OFFSET of keyvals and belongs to one kind of
 * object. A keyval that the user has freed stays valid while an attribute uses it,
 * because the delete callback of that attribute must still run (Section 7.7.2). Its entry
 * is reused once no attribute uses it. The keyvals below KEYVAL_OFFSET are predefined:
 * the user can read them but not set, delete or free them.
 *
 * The attributes are kept in the order they were set, because MPI_Finalize deletes the
 * attributes of MPI_COMM_SELF in the reverse order (Section 11.2.4). The callbacks may
 * create keyvals and set or delete attributes, which can move both arrays, so no pointer
 * into them is kept across a callback. */
#define KEYVAL_OFFSET HANDLE_OFFSET
enum copy_mode { COPY_NONE, COPY_VALUE, COPY_CALL };
struct keyval {
    int kind;    /* enum object_kind, or -1 for an unused entry */
    int freed;   /* the user has freed the keyval */
    int nattrs;  /* attributes that use the keyval */
    enum copy_mode copy;
    union {
        MPI_Comm_copy_attr_function *comm;
        MPI_Type_copy_attr_function *type;
        MPI_Win_copy_attr_function *win;
    } copy_fn;
    union {
        MPI_Comm_delete_attr_function *comm;
        MPI_Type_delete_attr_function *type;
        MPI_Win_delete_attr_function *win;
    } delete_fn;
    void *extra_state;
};
static struct keyval *keyvals = NULL;
static int num_keyvals = 0, keyvals_cap = 0;

struct attribute { int kind; intptr_t handle; int keyval; void *value; };
static struct attribute *attrs = NULL;
static int num_attrs = 0, attrs_cap = 0;

/* Grow *array, which holds *cap elements of the given size, to hold at least need. */
static int grow_array(void **array, int *cap, int need, size_t size) {
    if (need <= *cap) return MPI_SUCCESS;
    int n = *cap ? 2 * *cap : 16;
    while (n < need) n *= 2;
    void *p = realloc(*array, (size_t)n * size);
    if (!p) return MPI_ERR_NO_MEM;
    *array = p;
    *cap = n;
    return MPI_SUCCESS;
}

/* Create a keyval of the given kind with no callbacks, store it in *keyval and return its
 * entry, or return NULL if memory runs out. */
static struct keyval *keyval_create(int kind, int *keyval, void *extra_state) {
    int i = 0;
    while (i < num_keyvals && keyvals[i].kind != -1) i++;
    if (i == num_keyvals) {
        if (grow_array((void **)&keyvals, &keyvals_cap, num_keyvals + 1, sizeof(*keyvals)) != MPI_SUCCESS) return NULL;
        num_keyvals++;
    }
    struct keyval *kv = &keyvals[i];
    memset(kv, 0, sizeof(*kv));
    kv->kind = kind;
    kv->extra_state = extra_state;
    *keyval = KEYVAL_OFFSET + i;
    return kv;
}

/* Return the entry of a user keyval of the given kind, or NULL if keyval is not one. */
static struct keyval *keyval_lookup(int kind, int keyval) {
    int i = keyval - KEYVAL_OFFSET;
    if (i < 0 || i >= num_keyvals || keyvals[i].kind != kind) return NULL;
    return &keyvals[i];
}

static int keyval_free(int kind, int *keyval) {
    if (!keyval) return MPI_ERR_ARG;
    struct keyval *kv = keyval_lookup(kind, *keyval);
    if (!kv || kv->freed) return MPI_ERR_KEYVAL;
    kv->freed = 1;
    if (kv->nattrs == 0) kv->kind = -1;
    *keyval = MPI_KEYVAL_INVALID;
    return MPI_SUCCESS;
}

static int find_attr(int kind, intptr_t handle, int keyval) {
    for (int i = 0; i < num_attrs; i++)
        if (attrs[i].kind == kind && attrs[i].handle == handle && attrs[i].keyval == keyval) return i;
    return -1;
}

/* Append an attribute. The caller has counted it in the nattrs of its keyval. */
static int append_attr(int kind, intptr_t handle, int keyval, void *value) {
    int err = grow_array((void **)&attrs, &attrs_cap, num_attrs + 1, sizeof(*attrs));
    if (err != MPI_SUCCESS) return err;
    attrs[num_attrs++] = (struct attribute){ kind, handle, keyval, value };
    return MPI_SUCCESS;
}

/* Remove attribute i without its delete callback, and release its keyval. */
static void remove_attr(int i) {
    struct keyval *kv = &keyvals[attrs[i].keyval - KEYVAL_OFFSET];
    memmove(&attrs[i], &attrs[i + 1], (size_t)(num_attrs - i - 1) * sizeof(*attrs));
    num_attrs--;
    if (--kv->nattrs == 0 && kv->freed) kv->kind = -1;
}

static int call_copy_fn(int kind, intptr_t handle, int keyval, void *value, void **new_value, int *flag) {
    const struct keyval *kv = &keyvals[keyval - KEYVAL_OFFSET];
    *flag = 0;
    if (kv->copy == COPY_NONE) return MPI_SUCCESS;
    if (kv->copy == COPY_VALUE) { *new_value = value; *flag = 1; return MPI_SUCCESS; }
    switch (kind) {
    case OBJ_COMM: return kv->copy_fn.comm((MPI_Comm)handle, keyval, kv->extra_state, value, new_value, flag);
    case OBJ_TYPE: return kv->copy_fn.type((MPI_Datatype)handle, keyval, kv->extra_state, value, new_value, flag);
    default:       return kv->copy_fn.win((MPI_Win)handle, keyval, kv->extra_state, value, new_value, flag);
    }
}

static int call_delete_fn(int kind, intptr_t handle, int keyval, void *value) {
    const struct keyval *kv = &keyvals[keyval - KEYVAL_OFFSET];
    switch (kind) {
    case OBJ_COMM: return kv->delete_fn.comm ? kv->delete_fn.comm((MPI_Comm)handle, keyval, value, kv->extra_state) : MPI_SUCCESS;
    case OBJ_TYPE: return kv->delete_fn.type ? kv->delete_fn.type((MPI_Datatype)handle, keyval, value, kv->extra_state) : MPI_SUCCESS;
    default:       return kv->delete_fn.win ? kv->delete_fn.win((MPI_Win)handle, keyval, value, kv->extra_state) : MPI_SUCCESS;
    }
}

/* Delete an attribute with its delete callback. If the callback fails, the attribute
 * stays and the error of the callback is returned. */
static int attr_delete(int kind, intptr_t handle, int keyval) {
    int i = find_attr(kind, handle, keyval);
    if (i < 0) return MPI_SUCCESS;
    int err = call_delete_fn(kind, handle, keyval, attrs[i].value);
    if (err != MPI_SUCCESS) return err;
    if ((i = find_attr(kind, handle, keyval)) >= 0) remove_attr(i);
    return MPI_SUCCESS;
}

/* Store an attribute. A value that is already set is first deleted as by
 * MPI_*_delete_attr, so its delete callback runs. */
static int attr_set(int kind, intptr_t handle, int keyval, void *value) {
    if (!keyval_lookup(kind, keyval)) return MPI_ERR_KEYVAL;
    /* Count the new attribute first, so that deleting the old value does not release
     * the keyval. */
    keyvals[keyval - KEYVAL_OFFSET].nattrs++;
    int err = attr_delete(kind, handle, keyval);
    if (err == MPI_SUCCESS) err = append_attr(kind, handle, keyval, value);
    if (err != MPI_SUCCESS) {
        struct keyval *kv = &keyvals[keyval - KEYVAL_OFFSET];
        if (--kv->nattrs == 0 && kv->freed) kv->kind = -1;
    }
    return err;
}

static int attr_get(int kind, intptr_t handle, int keyval, void *attribute_val, int *flag) {
    if (!keyval_lookup(kind, keyval)) return MPI_ERR_KEYVAL;
    if (!attribute_val || !flag) return MPI_ERR_ARG;
    int i = find_attr(kind, handle, keyval);
    *flag = i >= 0;
    if (i >= 0) *(void **)attribute_val = attrs[i].value;
    return MPI_SUCCESS;
}

/* Delete every attribute of an object with its delete callback, the most recently set
 * first. Stop at the first callback that fails and return its error; the attributes not
 * yet deleted stay. */
static int attr_delete_all(int kind, intptr_t handle) {
    for (;;) {
        int i = num_attrs - 1;
        while (i >= 0 && !(attrs[i].kind == kind && attrs[i].handle == handle)) i--;
        if (i < 0) return MPI_SUCCESS;
        int err = attr_delete(kind, handle, attrs[i].keyval);
        if (err != MPI_SUCCESS) return err;
    }
}

/* Remove every attribute of an object without the delete callbacks. */
static void attr_drop_all(int kind, intptr_t handle) {
    for (int i = num_attrs - 1; i >= 0; i--)
        if (attrs[i].kind == kind && attrs[i].handle == handle) remove_attr(i);
}

/* Give newhandle the attributes of oldhandle that the copy callbacks copy, in the order
 * they were set (MPI_Comm_dup and MPI_Type_dup). If a callback fails, the copies made so
 * far are deleted with their delete callbacks and the error of the callback is returned. */
static int attr_copy_all(int kind, intptr_t oldhandle, intptr_t newhandle) {
    int n = 0;
    for (int i = 0; i < num_attrs; i++) n += attrs[i].kind == kind && attrs[i].handle == oldhandle;
    if (n == 0) return MPI_SUCCESS;
    /* The callbacks may change the attributes, so take the list of keyvals first. */
    int *keys = (int *)malloc((size_t)n * sizeof(int));
    if (!keys) return MPI_ERR_NO_MEM;
    for (int i = 0, k = 0; i < num_attrs; i++)
        if (attrs[i].kind == kind && attrs[i].handle == oldhandle) keys[k++] = attrs[i].keyval;
    int err = MPI_SUCCESS;
    for (int k = 0; k < n && err == MPI_SUCCESS; k++) {
        int i = find_attr(kind, oldhandle, keys[k]);
        if (i < 0) continue;
        void *new_value = NULL;
        int flag = 0;
        err = call_copy_fn(kind, oldhandle, keys[k], attrs[i].value, &new_value, &flag);
        if (err == MPI_SUCCESS && flag) {
            keyvals[keys[k] - KEYVAL_OFFSET].nattrs++;
            if ((err = append_attr(kind, newhandle, keys[k], new_value)) != MPI_SUCCESS)
                keyvals[keys[k] - KEYVAL_OFFSET].nattrs--;
        }
    }
    free(keys);
    if (err != MPI_SUCCESS) {
        attr_delete_all(kind, newhandle);
        attr_drop_all(kind, newhandle);
    }
    return err;
}

/* --- Error classes, codes and strings (MPI-5.0 Sections 9.4 and 9.5.1) --- */
/* The predefined error classes are MPI_SUCCESS to MPI_ERR_ABI, and the return codes of the
 * tool information interface are MPI_T_ERR_CANNOT_INIT to MPI_T_ERR_PVAR_NO_ATOMIC. Every
 * error code the stub returns is one of these classes. */
static const char *const error_strings[] = {
    [MPI_SUCCESS] = "MPI_SUCCESS: no error",
    [MPI_ERR_BUFFER] = "MPI_ERR_BUFFER: invalid buffer pointer argument",
    [MPI_ERR_COUNT] = "MPI_ERR_COUNT: invalid count argument",
    [MPI_ERR_TYPE] = "MPI_ERR_TYPE: invalid datatype argument",
    [MPI_ERR_TAG] = "MPI_ERR_TAG: invalid tag argument",
    [MPI_ERR_COMM] = "MPI_ERR_COMM: invalid communicator argument",
    [MPI_ERR_RANK] = "MPI_ERR_RANK: invalid rank argument",
    [MPI_ERR_REQUEST] = "MPI_ERR_REQUEST: invalid request argument",
    [MPI_ERR_ROOT] = "MPI_ERR_ROOT: invalid root argument",
    [MPI_ERR_GROUP] = "MPI_ERR_GROUP: invalid group argument",
    [MPI_ERR_OP] = "MPI_ERR_OP: invalid operation argument",
    [MPI_ERR_TOPOLOGY] = "MPI_ERR_TOPOLOGY: invalid topology argument",
    [MPI_ERR_DIMS] = "MPI_ERR_DIMS: invalid dimension argument",
    [MPI_ERR_ARG] = "MPI_ERR_ARG: invalid argument of some other kind",
    [MPI_ERR_UNKNOWN] = "MPI_ERR_UNKNOWN: unknown error",
    [MPI_ERR_TRUNCATE] = "MPI_ERR_TRUNCATE: message truncated on receive",
    [MPI_ERR_OTHER] = "MPI_ERR_OTHER: known error not in this list",
    [MPI_ERR_INTERN] = "MPI_ERR_INTERN: internal MPI (implementation) error",
    [MPI_ERR_PENDING] = "MPI_ERR_PENDING: pending request",
    [MPI_ERR_IN_STATUS] = "MPI_ERR_IN_STATUS: error code is in status",
    [MPI_ERR_ACCESS] = "MPI_ERR_ACCESS: permission denied",
    [MPI_ERR_AMODE] = "MPI_ERR_AMODE: error related to the amode passed to MPI_FILE_OPEN",
    [MPI_ERR_ASSERT] = "MPI_ERR_ASSERT: invalid assertion argument",
    [MPI_ERR_BAD_FILE] = "MPI_ERR_BAD_FILE: invalid file name (e.g., path name too long)",
    [MPI_ERR_BASE] = "MPI_ERR_BASE: invalid base passed to MPI_FREE_MEM",
    [MPI_ERR_CONVERSION] = "MPI_ERR_CONVERSION: an error occurred in a user supplied data conversion function",
    [MPI_ERR_DISP] = "MPI_ERR_DISP: invalid displacement argument",
    [MPI_ERR_DUP_DATAREP] = "MPI_ERR_DUP_DATAREP: conversion functions could not be registered because a data representation identifier that was already defined was passed to MPI_REGISTER_DATAREP",
    [MPI_ERR_FILE_EXISTS] = "MPI_ERR_FILE_EXISTS: file exists",
    [MPI_ERR_FILE_IN_USE] = "MPI_ERR_FILE_IN_USE: file operation could not be completed, as the file is currently open by some process",
    [MPI_ERR_FILE] = "MPI_ERR_FILE: invalid file handle argument",
    [MPI_ERR_INFO_KEY] = "MPI_ERR_INFO_KEY: key longer than MPI_MAX_INFO_KEY",
    [MPI_ERR_INFO_NOKEY] = "MPI_ERR_INFO_NOKEY: invalid key passed to MPI_INFO_DELETE",
    [MPI_ERR_INFO_VALUE] = "MPI_ERR_INFO_VALUE: value longer than MPI_MAX_INFO_VAL",
    [MPI_ERR_INFO] = "MPI_ERR_INFO: invalid info argument",
    [MPI_ERR_IO] = "MPI_ERR_IO: other I/O error",
    [MPI_ERR_KEYVAL] = "MPI_ERR_KEYVAL: invalid keyval argument",
    [MPI_ERR_LOCKTYPE] = "MPI_ERR_LOCKTYPE: invalid locktype argument",
    [MPI_ERR_NAME] = "MPI_ERR_NAME: invalid service name passed to MPI_LOOKUP_NAME",
    [MPI_ERR_NO_MEM] = "MPI_ERR_NO_MEM: MPI_ALLOC_MEM failed because memory is exhausted",
    [MPI_ERR_NOT_SAME] = "MPI_ERR_NOT_SAME: collective argument not identical on all processes, or collective routines called in a different order by different processes",
    [MPI_ERR_NO_SPACE] = "MPI_ERR_NO_SPACE: not enough space",
    [MPI_ERR_NO_SUCH_FILE] = "MPI_ERR_NO_SUCH_FILE: file does not exist",
    [MPI_ERR_PORT] = "MPI_ERR_PORT: invalid port name passed to MPI_COMM_CONNECT",
    [MPI_ERR_QUOTA] = "MPI_ERR_QUOTA: quota exceeded",
    [MPI_ERR_READ_ONLY] = "MPI_ERR_READ_ONLY: read-only file or file system",
    [MPI_ERR_RMA_ATTACH] = "MPI_ERR_RMA_ATTACH: memory cannot be attached (e.g., because of resource exhaustion)",
    [MPI_ERR_RMA_CONFLICT] = "MPI_ERR_RMA_CONFLICT: conflicting accesses to window",
    [MPI_ERR_RMA_RANGE] = "MPI_ERR_RMA_RANGE: target memory is not part of the window (in the case of a window created with MPI_WIN_CREATE_DYNAMIC, target memory is not attached)",
    [MPI_ERR_RMA_SHARED] = "MPI_ERR_RMA_SHARED: memory cannot be shared (e.g., some process in the group of the specified communicator cannot expose shared memory)",
    [MPI_ERR_RMA_SYNC] = "MPI_ERR_RMA_SYNC: wrong synchronization of RMA calls",
    [MPI_ERR_SERVICE] = "MPI_ERR_SERVICE: invalid service name passed to MPI_UNPUBLISH_NAME",
    [MPI_ERR_SIZE] = "MPI_ERR_SIZE: invalid size argument",
    [MPI_ERR_SPAWN] = "MPI_ERR_SPAWN: error in spawning processes",
    [MPI_ERR_UNSUPPORTED_DATAREP] = "MPI_ERR_UNSUPPORTED_DATAREP: unsupported datarep passed to MPI_FILE_SET_VIEW",
    [MPI_ERR_UNSUPPORTED_OPERATION] = "MPI_ERR_UNSUPPORTED_OPERATION: unsupported operation, such as seeking on a file that supports sequential access only",
    [MPI_ERR_WIN] = "MPI_ERR_WIN: invalid window argument",
    [MPI_ERR_RMA_FLAVOR] = "MPI_ERR_RMA_FLAVOR: passed window has the wrong flavor for the called function",
    [MPI_ERR_PROC_ABORTED] = "MPI_ERR_PROC_ABORTED: operation failed because a peer process has aborted",
    [MPI_ERR_VALUE_TOO_LARGE] = "MPI_ERR_VALUE_TOO_LARGE: value is too large to store",
    [MPI_ERR_SESSION] = "MPI_ERR_SESSION: invalid session argument",
    [MPI_ERR_ERRHANDLER] = "MPI_ERR_ERRHANDLER: invalid error handler argument",
    [MPI_ERR_ABI] = "MPI_ERR_ABI: the Fortran properties were set already",
};
static const char *const tool_error_strings[] = {
    [MPI_T_ERR_CANNOT_INIT - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_CANNOT_INIT: interface not in the state to be initialized",
    [MPI_T_ERR_NOT_ACCESSIBLE - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_NOT_ACCESSIBLE: requested functionality not accessible",
    [MPI_T_ERR_NOT_INITIALIZED - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_NOT_INITIALIZED: interface not initialized",
    [MPI_T_ERR_NOT_SUPPORTED - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_NOT_SUPPORTED: requested functionality not supported",
    [MPI_T_ERR_MEMORY - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_MEMORY: out of memory",
    [MPI_T_ERR_INVALID - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_INVALID: invalid or bad parameter value(s)",
    [MPI_T_ERR_INVALID_INDEX - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_INVALID_INDEX: the index is invalid",
    [MPI_T_ERR_INVALID_ITEM - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_INVALID_ITEM: the item index is invalid",
    [MPI_T_ERR_INVALID_SESSION - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_INVALID_SESSION: session argument is not a valid session",
    [MPI_T_ERR_INVALID_HANDLE - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_INVALID_HANDLE: the handle is invalid",
    [MPI_T_ERR_INVALID_NAME - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_INVALID_NAME: the variable or category name is invalid",
    [MPI_T_ERR_OUT_OF_HANDLES - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_OUT_OF_HANDLES: no more handles available",
    [MPI_T_ERR_OUT_OF_SESSIONS - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_OUT_OF_SESSIONS: no more sessions available",
    [MPI_T_ERR_CVAR_SET_NOT_NOW - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_CVAR_SET_NOT_NOW: variable cannot be set at this moment",
    [MPI_T_ERR_CVAR_SET_NEVER - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_CVAR_SET_NEVER: variable cannot be set until end of execution",
    [MPI_T_ERR_PVAR_NO_WRITE - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_PVAR_NO_WRITE: variable cannot be written or reset",
    [MPI_T_ERR_PVAR_NO_STARTSTOP - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_PVAR_NO_STARTSTOP: variable cannot be started or stopped",
    [MPI_T_ERR_PVAR_NO_ATOMIC - MPI_T_ERR_CANNOT_INIT] = "MPI_T_ERR_PVAR_NO_ATOMIC: variable cannot be read and written atomically",
};
#define NUM_ERROR_STRINGS ((int)(sizeof(error_strings) / sizeof(error_strings[0])))
#define NUM_TOOL_ERROR_STRINGS ((int)(sizeof(tool_error_strings) / sizeof(tool_error_strings[0])))

/* The string of a predefined error class, or NULL if errorcode is not one. */
static const char *predefined_error_string(int errorcode) {
    if (errorcode >= 0 && errorcode < NUM_ERROR_STRINGS) return error_strings[errorcode];
    int t = errorcode - MPI_T_ERR_CANNOT_INIT;
    if (t >= 0 && t < NUM_TOOL_ERROR_STRINGS) return tool_error_strings[t];
    return NULL;
}

/* The error classes and codes added with MPI_Add_error_class and MPI_Add_error_code. Both
 * take values above MPI_ERR_LASTCODE from one counter, which never goes back, so a removed
 * value is not given out again. A class is its own class. string is NULL until
 * MPI_Add_error_string sets it. */
struct user_error { int code, errclass; char *string; };
static struct user_error *user_errors = NULL;
static int num_user_errors = 0, user_errors_cap = 0;
static int next_error_code = MPI_ERR_LASTCODE + 1;
/* The value of the attribute MPI_LASTUSEDCODE of MPI_COMM_WORLD: the largest error class,
 * MPI_ERR_LASTCODE while the user has added none (Section 9.5.1). */
static int last_used_code = MPI_ERR_LASTCODE;

static struct user_error *find_user_error(int code) {
    for (int i = 0; i < num_user_errors; i++)
        if (user_errors[i].code == code) return &user_errors[i];
    return NULL;
}

static int add_user_error(int errclass, int *code) {
    if (!code) return MPI_ERR_ARG;
    if (next_error_code == INT_MAX) return MPI_ERR_INTERN;
    if (grow_array((void **)&user_errors, &user_errors_cap, num_user_errors + 1, sizeof(*user_errors)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
    int c = next_error_code++;
    user_errors[num_user_errors++] = (struct user_error){ c, errclass ? errclass : c, NULL };
    *code = c;
    return MPI_SUCCESS;
}

int MPI_Add_error_class(int *errorclass) {
    int err = add_user_error(0, errorclass);
    if (err == MPI_SUCCESS) last_used_code = *errorclass;
    return err;
}
int MPI_Add_error_code(int errorclass, int *errorcode) {
    /* errorclass is a predefined class other than MPI_SUCCESS, or one the user added. */
    struct user_error *e = find_user_error(errorclass);
    int predefined = errorclass > MPI_SUCCESS && errorclass <= MPI_ERR_ABI;
    if (!predefined && !(e && e->errclass == e->code)) return MPI_ERR_ARG;
    return add_user_error(errorclass, errorcode);
}
int MPI_Add_error_string(int errorcode, const char *string) {
    struct user_error *e = find_user_error(errorcode);
    if (!e || !string || strlen(string) >= MPI_MAX_ERROR_STRING) return MPI_ERR_ARG;
    char *copy = (char *)malloc(strlen(string) + 1);
    if (!copy) return MPI_ERR_NO_MEM;
    strcpy(copy, string);
    free(e->string);
    e->string = copy;
    return MPI_SUCCESS;
}
/* Removing what was not added, a class that still has codes, or a code that still has a
 * string is erroneous (Section 9.5.1); the stub returns MPI_ERR_ARG. It also refuses a class
 * that still has a string, which the mpi4py test suite expects. */
int MPI_Remove_error_class(int errorclass) {
    struct user_error *e = find_user_error(errorclass);
    if (!e || e->errclass != errorclass || e->string) return MPI_ERR_ARG;
    for (int i = 0; i < num_user_errors; i++)
        if (user_errors[i].errclass == errorclass && user_errors[i].code != errorclass) return MPI_ERR_ARG;
    *e = user_errors[--num_user_errors];
    last_used_code = MPI_ERR_LASTCODE;
    for (int i = 0; i < num_user_errors; i++)
        if (user_errors[i].errclass == user_errors[i].code && user_errors[i].code > last_used_code) last_used_code = user_errors[i].code;
    return MPI_SUCCESS;
}
int MPI_Remove_error_code(int errorcode) {
    struct user_error *e = find_user_error(errorcode);
    if (!e || e->errclass == errorcode || e->string) return MPI_ERR_ARG;
    *e = user_errors[--num_user_errors];
    return MPI_SUCCESS;
}
int MPI_Remove_error_string(int errorcode) {
    struct user_error *e = find_user_error(errorcode);
    if (!e || !e->string) return MPI_ERR_ARG;
    free(e->string);
    e->string = NULL;
    return MPI_SUCCESS;
}
int MPI_Error_class(int errorcode, int *errorclass) {
    if (!errorclass) return MPI_ERR_ARG;
    struct user_error *e = find_user_error(errorcode);
    if (e) { *errorclass = e->errclass; return MPI_SUCCESS; }
    if (!predefined_error_string(errorcode)) return MPI_ERR_ARG;
    /* The MPI_T_ERR_* return codes of the tool interface (Section 15.3.10) belong to no
     * class of Tables 9.1 and 9.2; MPI_ERR_OTHER is "known error not in this list". */
    *errorclass = errorcode <= MPI_ERR_ABI ? errorcode : MPI_ERR_OTHER;
    return MPI_SUCCESS;
}
/* A user error code or class without a string has the empty string (Section 9.5.1). */
int MPI_Error_string(int errorcode, char *string, int *resultlen) {
    if (!string || !resultlen) return MPI_ERR_ARG;
    struct user_error *e = find_user_error(errorcode);
    const char *s = e ? (e->string ? e->string : "") : predefined_error_string(errorcode);
    if (!s) return MPI_ERR_ARG;
    strcpy(string, s);
    *resultlen = (int)strlen(s);
    return MPI_SUCCESS;
}

/* --- Error handlers (MPI-5.0 Sections 9.3 and 9.5.2) --- */
/* An error handler made by MPI_XXX_create_errhandler has the handle ERRH_OFFSET + i. It is
 * reference counted: the handle from the constructor, every handle that
 * MPI_XXX_get_errhandler returned, and every object it is attached to hold one reference.
 * MPI_Errhandler_free drops one, and the entry is reused when none remain.
 *
 * The stub returns every error to the caller, as if every object had MPI_ERRORS_RETURN
 * attached: no MPI procedure invokes an error handler when it fails. Only
 * MPI_XXX_call_errhandler invokes them. The handler that MPI_XXX_get_errhandler reports is
 * the one the standard prescribes: MPI_ERRORS_ARE_FATAL for the predefined communicators
 * and new windows, the handler of the parent for a new communicator, and the default file
 * handler, MPI_ERRORS_RETURN unless the user changes it, for a new file (Section 14.7). */
struct errhandler { int kind; void (*fn)(void); int refs; };
static struct errhandler *errhandlers = NULL;
static int num_errhandlers = 0, errhandlers_cap = 0;
#define ERRH_OFFSET HANDLE_OFFSET

/* The handler attached to each object that has one other than its default. */
struct errhandler_link { int kind; intptr_t handle; MPI_Errhandler errhandler; };
static struct errhandler_link *errhandler_links = NULL;
static int num_errhandler_links = 0, errhandler_links_cap = 0;

static int errhandler_is_predefined(MPI_Errhandler e) {
    return e == MPI_ERRORS_ARE_FATAL || e == MPI_ERRORS_ABORT || e == MPI_ERRORS_RETURN;
}
/* The entry of a user error handler, or NULL. */
static struct errhandler *errhandler_entry(MPI_Errhandler e) {
    intptr_t i = (intptr_t)e - ERRH_OFFSET;
    return i >= 0 && i < num_errhandlers && errhandlers[i].refs > 0 ? &errhandlers[i] : NULL;
}
static void errhandler_ref(MPI_Errhandler e) { struct errhandler *h = errhandler_entry(e); if (h) h->refs++; }
static void errhandler_release(MPI_Errhandler e) { struct errhandler *h = errhandler_entry(e); if (h) h->refs--; }

static int errhandler_create(int kind, void (*fn)(void), MPI_Errhandler *errhandler) {
    if (!errhandler || !fn) return MPI_ERR_ARG;
    int i = 0;
    while (i < num_errhandlers && errhandlers[i].refs > 0) i++;
    if (i == num_errhandlers) {
        if (grow_array((void **)&errhandlers, &errhandlers_cap, num_errhandlers + 1, sizeof(*errhandlers)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
        num_errhandlers++;
    }
    errhandlers[i] = (struct errhandler){ kind, fn, 1 };
    *errhandler = (MPI_Errhandler)(intptr_t)(ERRH_OFFSET + i);
    return MPI_SUCCESS;
}

static struct errhandler_link *find_errhandler_link(int kind, intptr_t handle) {
    for (int i = 0; i < num_errhandler_links; i++)
        if (errhandler_links[i].kind == kind && errhandler_links[i].handle == handle) return &errhandler_links[i];
    return NULL;
}
/* The error handler attached to an object. */
static MPI_Errhandler errhandler_of(int kind, intptr_t handle) {
    struct errhandler_link *l = find_errhandler_link(kind, handle);
    if (l) return l->errhandler;
    if (kind == OBJ_FILE) return handle == (intptr_t)MPI_FILE_NULL ? MPI_ERRORS_RETURN : errhandler_of(OBJ_FILE, (intptr_t)MPI_FILE_NULL);
    return MPI_ERRORS_ARE_FATAL;
}
/* Attach e to an object, in place of the handler it had. */
static int errhandler_attach(int kind, intptr_t handle, MPI_Errhandler e) {
    struct errhandler_link *l = find_errhandler_link(kind, handle);
    if (!l) {
        if (grow_array((void **)&errhandler_links, &errhandler_links_cap, num_errhandler_links + 1, sizeof(*errhandler_links)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
        l = &errhandler_links[num_errhandler_links++];
        *l = (struct errhandler_link){ kind, handle, MPI_ERRORS_ARE_FATAL };
    }
    errhandler_ref(e);
    errhandler_release(l->errhandler);
    l->errhandler = e;
    return MPI_SUCCESS;
}
/* Forget the handler of an object that is freed, because the stub reuses handles. */
static void errhandler_detach(int kind, intptr_t handle) {
    struct errhandler_link *l = find_errhandler_link(kind, handle);
    if (!l) return;
    errhandler_release(l->errhandler);
    *l = errhandler_links[--num_errhandler_links];
}
/* Give a new object the handler that the object it was made from has now: a communicator
 * the handler of its parent, a file the default file handler. If memory runs out, the new
 * object keeps its default. */
static void errhandler_inherit(int kind, intptr_t handle, intptr_t parent) {
    errhandler_detach(kind, handle);
    errhandler_attach(kind, handle, errhandler_of(kind, parent));
}

/* An error handler that can be attached to objects of this kind: a predefined one, or one
 * made for this kind. */
static int errhandler_check(int kind, MPI_Errhandler e) {
    if (errhandler_is_predefined(e)) return MPI_SUCCESS;
    struct errhandler *h = errhandler_entry(e);
    if (!h) return MPI_ERR_ERRHANDLER;
    return h->kind == kind ? MPI_SUCCESS : MPI_ERR_ARG;
}
/* MPI_XXX_set_errhandler */
static int errhandler_set(int kind, intptr_t handle, MPI_Errhandler e) {
    int err = errhandler_check(kind, e);
    return err != MPI_SUCCESS ? err : errhandler_attach(kind, handle, e);
}
/* MPI_XXX_get_errhandler: the caller gets a reference, which it frees with
 * MPI_Errhandler_free (Section 9.3). */
static int errhandler_get(int kind, intptr_t handle, MPI_Errhandler *e) {
    if (!e) return MPI_ERR_ARG;
    *e = errhandler_of(kind, handle);
    errhandler_ref(*e);
    return MPI_SUCCESS;
}
/* MPI_XXX_call_errhandler (Section 9.5.2): a user handler gets the address of the object
 * handle and of the error code, and no further arguments. MPI_ERRORS_ARE_FATAL and
 * MPI_ERRORS_ABORT print the error string and end the process with MPI_Abort, whose exit
 * status is the error code, or 1 for MPI_SUCCESS. */
static int errhandler_call(int kind, intptr_t handle, int errorcode) {
    MPI_Errhandler e = errhandler_of(kind, handle);
    if (e == MPI_ERRORS_RETURN) return MPI_SUCCESS;
    if (e == MPI_ERRORS_ARE_FATAL || e == MPI_ERRORS_ABORT) {
        char s[MPI_MAX_ERROR_STRING];
        int len = 0;
        if (MPI_Error_string(errorcode, s, &len) != MPI_SUCCESS) strcpy(s, "unknown error code");
        fprintf(stderr, "MPI error %d: %s\n", errorcode, s);
        return MPI_Abort(MPI_COMM_WORLD, errorcode != MPI_SUCCESS ? errorcode : 1);
    }
    struct errhandler *h = errhandler_entry(e);
    if (!h) return MPI_ERR_INTERN;
    void (*fn)(void) = h->fn; /* the handler may create error handlers, which moves h */
    switch (kind) {
        case OBJ_COMM: { MPI_Comm c = (MPI_Comm)handle; ((MPI_Comm_errhandler_function *)fn)(&c, &errorcode); break; }
        case OBJ_WIN: { MPI_Win w = (MPI_Win)handle; ((MPI_Win_errhandler_function *)fn)(&w, &errorcode); break; }
        case OBJ_FILE: { MPI_File f = (MPI_File)handle; ((MPI_File_errhandler_function *)fn)(&f, &errorcode); break; }
        case OBJ_SESSION: { MPI_Session s = (MPI_Session)handle; ((MPI_Session_errhandler_function *)fn)(&s, &errorcode); break; }
    }
    return MPI_SUCCESS;
}

int MPI_Errhandler_free(MPI_Errhandler *errhandler) {
    if (!errhandler) return MPI_ERR_ARG;
    if (!errhandler_is_predefined(*errhandler)) {
        if (!errhandler_entry(*errhandler)) return MPI_ERR_ERRHANDLER;
        errhandler_release(*errhandler);
    }
    *errhandler = MPI_ERRHANDLER_NULL;
    return MPI_SUCCESS;
}

/* Sessions: entry i is the session SESSION_OFFSET + i, live from MPI_Session_init to
 * MPI_Session_finalize. */
#define SESSION_OFFSET HANDLE_OFFSET
static unsigned char *sessions_live = NULL;
static int num_sessions = 0, sessions_cap = 0;
static int session_valid(MPI_Session session) {
    intptr_t i = (intptr_t)session - SESSION_OFFSET;
    return i >= 0 && i < num_sessions && sessions_live[i];
}
#define CHECK_SESSION(session) do { if (!session_valid(session)) return MPI_ERR_SESSION; } while (0)

/* Windows (MPI-5.0 Chapter 12): entry i is the window HANDLE_OFFSET + i, from its creation
 * to MPI_Win_free, and NULL after. Window handles are not reused. The window of the one
 * process is the memory [base, base + size); a dynamic window is instead the memory
 * attached to it, and target displacements are absolute addresses (Section 12.2.4). Each
 * entry is allocated on its own, because MPI_Win_get_attr returns pointers to its fields. */
struct win_region { char *base; MPI_Aint size; };
struct win {
    int flavor, model, disp_unit;
    char *base;
    MPI_Aint size;
    void *owned;                   /* the memory of MPI_Win_allocate, freed with the window */
    struct win_region *regions;    /* dynamic: the attached memory */
    int nregions, regions_cap;
};
static struct win **wins = NULL;
static int num_wins = 0, wins_cap = 0;
static struct win *win_get(MPI_Win win) {
    intptr_t i = (intptr_t)win - HANDLE_OFFSET;
    return i >= 0 && i < num_wins ? wins[i] : NULL;
}
#define CHECK_WIN(win) do { if (!win_get(win)) return MPI_ERR_WIN; } while (0)
/* Make a window of the given flavor over [base, base + size). */
static int win_new(int flavor, void *base, MPI_Aint size, MPI_Aint disp_unit, void *owned, MPI_Win *win) {
    if (!win) return MPI_ERR_ARG;
    if (size < 0) return MPI_ERR_SIZE;
    if (disp_unit <= 0 || disp_unit > INT_MAX) return MPI_ERR_DISP;
    struct win *w = (struct win *)calloc(1, sizeof(*w));
    if (!w || grow_array((void **)&wins, &wins_cap, num_wins + 1, sizeof(*wins)) != MPI_SUCCESS) { free(w); return MPI_ERR_NO_MEM; }
    /* One process sees its own memory directly: the unified model (Section 12.4). */
    *w = (struct win){ flavor, MPI_WIN_UNIFIED, (int)disp_unit, (char *)base, size, owned, NULL, 0, 0 };
    wins[num_wins] = w;
    *win = (MPI_Win)(intptr_t)(HANDLE_OFFSET + num_wins++);
    return MPI_SUCCESS;
}

/* The two process sets every implementation provides; both hold the one process. */
#define NUM_PSETS 2
static const char *const psets[NUM_PSETS] = {"mpi://WORLD", "mpi://SELF"};
static int is_pset(const char *name) {
    for (int i = 0; i < NUM_PSETS; i++)
        if (strcmp(name, psets[i]) == 0) return 1;
    return 0;
}

/* A new communicator made from parent, or MPI_COMM_NULL if every id is in use. It inherits
 * the error handler of parent (Section 9.3.1); without a parent, MPI_COMM_NULL, it gets the
 * default, MPI_ERRORS_ARE_FATAL. */
static MPI_Comm comm_new(MPI_Comm parent) {
    int cid = find_free_comm_id();
    if (cid < 0) return MPI_COMM_NULL;
    errhandler_inherit(OBJ_COMM, (intptr_t)cid, (intptr_t)parent);
    return (MPI_Comm)(intptr_t)cid;
}

/* MPI_Comm_create_from_group and MPI_Intercomm_create_from_groups: a new communicator with
 * the error handler e, or MPI_COMM_NULL if a group is MPI_GROUP_EMPTY (Sections 7.4.2 and
 * 7.6.2). */
static int comm_from_group(MPI_Group group, MPI_Group remote_group, MPI_Errhandler e, MPI_Comm *newcomm) {
    if (group == MPI_GROUP_NULL || remote_group == MPI_GROUP_NULL) return MPI_ERR_GROUP;
    if (!newcomm) return MPI_ERR_ARG;
    int err = errhandler_check(OBJ_COMM, e);
    if (err != MPI_SUCCESS) return err;
    if (group == MPI_GROUP_EMPTY || remote_group == MPI_GROUP_EMPTY) { *newcomm = MPI_COMM_NULL; return MPI_SUCCESS; }
    int cid = find_free_comm_id();
    if (cid < 0) return MPI_ERR_INTERN;
    errhandler_detach(OBJ_COMM, (intptr_t)cid);
    if (errhandler_attach(OBJ_COMM, (intptr_t)cid, e) != MPI_SUCCESS) { comm_active[cid] = 0; return MPI_ERR_NO_MEM; }
    *newcomm = (MPI_Comm)(intptr_t)cid;
    return MPI_SUCCESS;
}

/* Create a communicator from parent with topology t, which it takes ownership of. */
static int create_topo_comm(MPI_Comm parent, struct comm_topo *t, MPI_Comm *newcomm) {
    MPI_Comm c = comm_new(parent);
    if (c == MPI_COMM_NULL) { topo_free(t); return MPI_ERR_INTERN; }
    set_comm_topology(comm_index(c), t);
    *newcomm = c;
    return MPI_SUCCESS;
}

/* --- Datatypes --- */
/* Every datatype, predefined or derived, is described by a struct dtype. It holds the type
 * map in a compact form, and for a derived datatype also the arguments of its constructor,
 * which MPI_Type_get_envelope and MPI_Type_get_contents return (MPI-5.0 Section 5.1.13).
 * The type map is one of three layouts:
 *   - basic: one element of a predefined type;
 *   - vector: count blocks of blocklen copies of one child type, stride bytes apart;
 *   - blocks: nblocks blocks, block j holding blens[j] copies of children[j] at disps[j].
 * Within a block, the copies of a child follow one another at the child's extent. Every
 * constructor maps to one of these layouts. Subarrays and distributed arrays use one blocks
 * layout per dimension, nested from the innermost dimension out.
 *
 * Datatypes are reference counted. The user's handle holds one reference until
 * MPI_Type_free, and so does every datatype built on it, every pending receive into it and
 * every handle that MPI_Type_get_contents returns. The entry is reused only when the count
 * drops to zero, so a datatype freed while still in use keeps working (Section 5.1.9).
 *
 * The sizes of the C types come from the compiler, so they are right on LP64, LLP64 and
 * wasm32 alike. The Fortran types have the sizes of gfortran's defaults: INTEGER, REAL and
 * LOGICAL take 4 bytes, DOUBLE PRECISION 8. */
enum type_layout { LAYOUT_BASIC, LAYOUT_VECTOR, LAYOUT_BLOCKS };
/* How MPI_Pack_external converts a basic element to "external32" (Section 14.5.2). */
enum ext_kind { EXT_BYTES, EXT_SIGNED, EXT_UNSIGNED, EXT_FLOAT, EXT_LONG_DOUBLE };

struct dtype {
    MPI_Datatype handle;
    int slot;              /* index in derived_types, or -1 for a named predefined datatype */
    int refs;
    /* The handles the user holds: one from the constructor and one from each
     * MPI_Type_get_contents that returned it. When MPI_Type_free frees the last, the
     * attributes and the name go. */
    int user_refs;
    int predefined;        /* named or unnamed predefined: MPI_Type_free fails */
    int committed;
    /* The constructor arguments that MPI_Type_get_contents returns. */
    int combiner;
    int large;             /* made by a large-count (_c) constructor */
    MPI_Count ni, na, nc, nd;
    int *ints;
    MPI_Aint *addrs;
    MPI_Count *counts;
    MPI_Datatype *types;
    /* The type map. */
    MPI_Count size;        /* bytes of data in one copy */
    MPI_Count ext_size;    /* bytes of one copy in "external32" */
    MPI_Count nelems;      /* basic elements in one copy */
    MPI_Aint lb, ub, true_lb, true_ub;
    int align;             /* the largest alignment of a basic element */
    int markers;           /* the bounds were set explicitly: resized, subarray or darray */
    int dense;             /* the data of one copy fill [true_lb, true_ub) in type-map order */
    struct dtype *basic;   /* the type of every basic element, or NULL if they differ */
    enum type_layout layout;
    enum ext_kind ext;     /* basic: how each of the parts (2 for complex) is converted */
    int parts;
    MPI_Count count, blocklen;  /* vector */
    MPI_Aint stride;
    MPI_Count nblocks;          /* blocks; a vector has one child */
    MPI_Aint *disps;
    MPI_Count *blens;
    struct dtype **children;
};

/* The named predefined datatypes have the handles 0x201 to 0x2ff. */
#define PREDEF_FIRST 0x201
#define PREDEF_END 0x300
static struct dtype predef_types[PREDEF_END - PREDEF_FIRST];
static int predef_ready = 0;
/* The pair types (MPI_FLOAT_INT and so on) are predefined, but their type map has two
 * elements, which these arrays hold. */
#define NUM_PAIRS 9
static struct dtype *pair_children[NUM_PAIRS][2];
static MPI_Aint pair_disps[NUM_PAIRS][2];
static MPI_Count pair_blens[NUM_PAIRS][2];
static int num_pairs = 0;
/* Derived and unnamed predefined datatypes: entry i has the handle TYPE_OFFSET + i. */
#define TYPE_OFFSET HANDLE_OFFSET
static struct dtype **derived_types = NULL;
static int num_derived = 0, derived_cap = 0, next_derived = 0;

static void type_finish(struct dtype *t);

static void set_basic(MPI_Datatype h, size_t size, size_t align, MPI_Count ext_size, enum ext_kind ext, int parts) {
    struct dtype *t = &predef_types[(intptr_t)h - PREDEF_FIRST];
    t->handle = h; t->slot = -1; t->refs = 1; t->predefined = 1; t->committed = 1;
    t->combiner = MPI_COMBINER_NAMED;
    t->layout = LAYOUT_BASIC; t->ext = ext; t->parts = parts;
    t->size = (MPI_Count)size; t->ext_size = ext_size; t->nelems = 1;
    t->lb = 0; t->ub = (MPI_Aint)size; t->true_lb = 0; t->true_ub = (MPI_Aint)size;
    t->align = (int)align; t->dense = 1; t->basic = t;
}

/* A pair type: a value at offset 0 and an index at offset index_at, with the extent of the
 * C struct that holds both. */
static void set_pair(MPI_Datatype h, MPI_Datatype value, MPI_Datatype index, size_t index_at, size_t extent) {
    struct dtype *t = &predef_types[(intptr_t)h - PREDEF_FIRST];
    int k = num_pairs++;
    t->handle = h; t->slot = -1; t->refs = 1; t->predefined = 1; t->committed = 1;
    t->combiner = MPI_COMBINER_NAMED;
    t->layout = LAYOUT_BLOCKS; t->nblocks = 2;
    t->children = pair_children[k]; t->disps = pair_disps[k]; t->blens = pair_blens[k];
    t->children[0] = &predef_types[(intptr_t)value - PREDEF_FIRST];
    t->children[1] = &predef_types[(intptr_t)index - PREDEF_FIRST];
    t->disps[0] = 0; t->disps[1] = (MPI_Aint)index_at;
    t->blens[0] = t->blens[1] = 1;
    type_finish(t);
    t->ub = (MPI_Aint)extent;
}

#define BASIC(h, T, ext_size, ext) set_basic(h, sizeof(T), _Alignof(T), ext_size, ext, 1)
#define COMPLEX(h, T, ext_size, ext) set_basic(h, 2 * sizeof(T), _Alignof(T), ext_size, ext, 2)
/* The fixed-size Fortran types are aligned to their size, or to the size of one part for a
 * complex type, as gfortran aligns them; REAL16 and INTEGER16 take 16 bytes. */
#define FIXED(h, n, ext) set_basic(h, n, n, n, ext, 1)
#define FIXED_COMPLEX(h, n, ext) set_basic(h, n, (n) / 2, n, ext, 2)
#define PAIR(h, V, I, value, index) do { struct pair_layout { V v; I i; }; \
    set_pair(h, value, index, offsetof(struct pair_layout, i), sizeof(struct pair_layout)); } while (0)

static void types_init(void) {
    predef_ready = 1;
    BASIC(MPI_AINT, MPI_Aint, 8, EXT_SIGNED);
    BASIC(MPI_COUNT, MPI_Count, 8, EXT_SIGNED);
    BASIC(MPI_OFFSET, MPI_Offset, 8, EXT_SIGNED);
    FIXED(MPI_PACKED, 1, EXT_BYTES);
    FIXED(MPI_BYTE, 1, EXT_BYTES);
    BASIC(MPI_CHAR, char, 1, EXT_BYTES);
    BASIC(MPI_SIGNED_CHAR, signed char, 1, EXT_SIGNED);
    BASIC(MPI_UNSIGNED_CHAR, unsigned char, 1, EXT_UNSIGNED);
    BASIC(MPI_WCHAR, wchar_t, 2, EXT_UNSIGNED);
    BASIC(MPI_SHORT, short, 2, EXT_SIGNED);
    BASIC(MPI_INT, int, 4, EXT_SIGNED);
    BASIC(MPI_LONG, long, 4, EXT_SIGNED);
    BASIC(MPI_LONG_LONG, long long, 8, EXT_SIGNED);
    BASIC(MPI_UNSIGNED_SHORT, unsigned short, 2, EXT_UNSIGNED);
    BASIC(MPI_UNSIGNED, unsigned, 4, EXT_UNSIGNED);
    BASIC(MPI_UNSIGNED_LONG, unsigned long, 4, EXT_UNSIGNED);
    BASIC(MPI_UNSIGNED_LONG_LONG, unsigned long long, 8, EXT_UNSIGNED);
    BASIC(MPI_FLOAT, float, 4, EXT_FLOAT);
    BASIC(MPI_DOUBLE, double, 8, EXT_FLOAT);
    BASIC(MPI_LONG_DOUBLE, long double, 16, EXT_LONG_DOUBLE);
    COMPLEX(MPI_C_FLOAT_COMPLEX, float, 8, EXT_FLOAT);
    COMPLEX(MPI_CXX_FLOAT_COMPLEX, float, 8, EXT_FLOAT);
    COMPLEX(MPI_C_DOUBLE_COMPLEX, double, 16, EXT_FLOAT);
    COMPLEX(MPI_CXX_DOUBLE_COMPLEX, double, 16, EXT_FLOAT);
    COMPLEX(MPI_C_LONG_DOUBLE_COMPLEX, long double, 32, EXT_LONG_DOUBLE);
    COMPLEX(MPI_CXX_LONG_DOUBLE_COMPLEX, long double, 32, EXT_LONG_DOUBLE);
    BASIC(MPI_C_BOOL, _Bool, 1, EXT_UNSIGNED);
    BASIC(MPI_CXX_BOOL, _Bool, 1, EXT_UNSIGNED);
    BASIC(MPI_INT8_T, int8_t, 1, EXT_SIGNED);
    BASIC(MPI_INT16_T, int16_t, 2, EXT_SIGNED);
    BASIC(MPI_INT32_T, int32_t, 4, EXT_SIGNED);
    BASIC(MPI_INT64_T, int64_t, 8, EXT_SIGNED);
    BASIC(MPI_UINT8_T, uint8_t, 1, EXT_UNSIGNED);
    BASIC(MPI_UINT16_T, uint16_t, 2, EXT_UNSIGNED);
    BASIC(MPI_UINT32_T, uint32_t, 4, EXT_UNSIGNED);
    BASIC(MPI_UINT64_T, uint64_t, 8, EXT_UNSIGNED);
    FIXED(MPI_CHARACTER, 1, EXT_BYTES);
    FIXED(MPI_LOGICAL, 4, EXT_UNSIGNED);
    FIXED(MPI_INTEGER, 4, EXT_SIGNED);
    FIXED(MPI_REAL, 4, EXT_FLOAT);
    FIXED(MPI_DOUBLE_PRECISION, 8, EXT_FLOAT);
    FIXED_COMPLEX(MPI_COMPLEX, 8, EXT_FLOAT);
    FIXED_COMPLEX(MPI_DOUBLE_COMPLEX, 16, EXT_FLOAT);
    FIXED(MPI_LOGICAL1, 1, EXT_UNSIGNED);
    FIXED(MPI_LOGICAL2, 2, EXT_UNSIGNED);
    FIXED(MPI_LOGICAL4, 4, EXT_UNSIGNED);
    FIXED(MPI_LOGICAL8, 8, EXT_UNSIGNED);
    FIXED(MPI_LOGICAL16, 16, EXT_UNSIGNED);
    FIXED(MPI_INTEGER1, 1, EXT_SIGNED);
    FIXED(MPI_INTEGER2, 2, EXT_SIGNED);
    FIXED(MPI_INTEGER4, 4, EXT_SIGNED);
    FIXED(MPI_INTEGER8, 8, EXT_SIGNED);
    FIXED(MPI_INTEGER16, 16, EXT_SIGNED);
    FIXED(MPI_REAL2, 2, EXT_FLOAT);
    FIXED(MPI_REAL4, 4, EXT_FLOAT);
    FIXED(MPI_REAL8, 8, EXT_FLOAT);
    FIXED(MPI_REAL16, 16, EXT_FLOAT);
    FIXED_COMPLEX(MPI_COMPLEX4, 4, EXT_FLOAT);
    FIXED_COMPLEX(MPI_COMPLEX8, 8, EXT_FLOAT);
    FIXED_COMPLEX(MPI_COMPLEX16, 16, EXT_FLOAT);
    FIXED_COMPLEX(MPI_COMPLEX32, 32, EXT_FLOAT);
    PAIR(MPI_FLOAT_INT, float, int, MPI_FLOAT, MPI_INT);
    PAIR(MPI_DOUBLE_INT, double, int, MPI_DOUBLE, MPI_INT);
    PAIR(MPI_LONG_INT, long, int, MPI_LONG, MPI_INT);
    PAIR(MPI_2INT, int, int, MPI_INT, MPI_INT);
    PAIR(MPI_SHORT_INT, short, int, MPI_SHORT, MPI_INT);
    PAIR(MPI_LONG_DOUBLE_INT, long double, int, MPI_LONG_DOUBLE, MPI_INT);
    PAIR(MPI_2REAL, float, float, MPI_REAL, MPI_REAL);
    PAIR(MPI_2DOUBLE_PRECISION, double, double, MPI_DOUBLE_PRECISION, MPI_DOUBLE_PRECISION);
    PAIR(MPI_2INTEGER, int32_t, int32_t, MPI_INTEGER, MPI_INTEGER);
}
#undef BASIC
#undef COMPLEX
#undef FIXED
#undef FIXED_COMPLEX
#undef PAIR

/* The datatype with handle h, or NULL if h is not a valid datatype. */
static struct dtype *type_get(MPI_Datatype h) {
    intptr_t id = (intptr_t)h;
    if (id >= PREDEF_FIRST && id < PREDEF_END) {
        if (!predef_ready) types_init();
        struct dtype *t = &predef_types[id - PREDEF_FIRST];
        return t->refs ? t : NULL;
    }
    id -= TYPE_OFFSET;
    return id >= 0 && id < num_derived ? derived_types[id] : NULL;
}

static void type_ref(struct dtype *t) { if (t->slot >= 0) t->refs++; }

static void type_release(struct dtype *t) {
    if (!t || t->slot < 0 || --t->refs > 0) return;
    MPI_Count nchildren = t->layout == LAYOUT_BLOCKS ? t->nblocks : 1;
    for (MPI_Count j = 0; j < nchildren; j++) type_release(t->children[j]);
    for (MPI_Count j = 0; j < t->nd; j++) type_release(type_get(t->types[j]));
    derived_types[t->slot] = NULL;
    free(t->children); free(t->disps); free(t->blens);
    free(t->ints); free(t->addrs); free(t->counts); free(t->types);
    free(t);
}

/* A new derived datatype with room for nblocks children, or NULL if memory runs out. */
static struct dtype *type_alloc(enum type_layout layout, MPI_Count nblocks) {
    if (nblocks < 0 || (uint64_t)nblocks > SIZE_MAX / sizeof(MPI_Count)) return NULL;
    size_t n = nblocks > 0 ? (size_t)nblocks : 1;
    int i = -1;
    for (int k = 0; k < num_derived && i < 0; k++) {
        int j = (next_derived + k) % num_derived;
        if (!derived_types[j]) i = j;
    }
    if (i < 0) {
        if (num_derived == INT_MAX - TYPE_OFFSET) return NULL;
        if (grow_array((void **)&derived_types, &derived_cap, num_derived + 1, sizeof(*derived_types)) != MPI_SUCCESS) return NULL;
        i = num_derived;
        derived_types[i] = NULL;
    }
    struct dtype *t = (struct dtype *)calloc(1, sizeof(*t));
    if (t) t->children = (struct dtype **)calloc(n, sizeof(*t->children));
    if (t && layout == LAYOUT_BLOCKS) {
        t->disps = (MPI_Aint *)calloc(n, sizeof(*t->disps));
        t->blens = (MPI_Count *)calloc(n, sizeof(*t->blens));
    }
    if (!t || !t->children || (layout == LAYOUT_BLOCKS && (!t->disps || !t->blens))) {
        if (t) { free(t->children); free(t->disps); free(t->blens); }
        free(t);
        return NULL;
    }
    if (i == num_derived) num_derived++;
    t->handle = (MPI_Datatype)(intptr_t)(TYPE_OFFSET + i);
    t->slot = i;
    t->refs = 1;
    t->layout = layout;
    t->nblocks = layout == LAYOUT_BLOCKS ? nblocks : 1;
    derived_types[i] = t;
    next_derived = i + 1;
    return t;
}

/* Make block j of t hold blen copies of c at disp bytes. */
static void set_block(struct dtype *t, MPI_Count j, MPI_Aint disp, MPI_Count blen, struct dtype *c) {
    t->disps[j] = disp;
    t->blens[j] = blen;
    t->children[j] = c;
    type_ref(c);
}

/* Compute the size, the bounds and the flags of t from its layout. An empty block does not
 * count, nor does a block of a child without data, unless the child has explicit bounds. */
static void type_finish(struct dtype *t) {
    int any = 0, any_data = 0, mixed = 0;
    MPI_Aint next = 0;
    t->size = t->ext_size = t->nelems = 0;
    t->lb = t->ub = t->true_lb = t->true_ub = 0;
    t->align = 1; t->markers = 0; t->dense = 1; t->basic = NULL;
    MPI_Count nb = t->layout == LAYOUT_VECTOR ? 1 : t->nblocks;
    for (MPI_Count j = 0; j < nb; j++) {
        struct dtype *c = t->children[j];
        int vector = t->layout == LAYOUT_VECTOR;
        MPI_Count blen = vector ? t->blocklen : t->blens[j];
        MPI_Count reps = vector ? t->count : 1; /* copies of the block */
        MPI_Aint step = vector ? t->stride : 0;
        MPI_Aint disp = vector ? 0 : t->disps[j];
        if (c->align > t->align) t->align = c->align;
        if (c->markers) t->markers = 1;
        if (blen == 0 || reps == 0) continue;
        MPI_Aint ex = c->ub - c->lb;
        MPI_Aint a = (MPI_Aint)(blen - 1) * ex, b = (MPI_Aint)(reps - 1) * step;
        MPI_Aint lo = disp + (a < 0 ? a : 0) + (b < 0 ? b : 0);
        MPI_Aint hi = disp + (a > 0 ? a : 0) + (b > 0 ? b : 0);
        if (c->size > 0 || c->markers) {
            if (!any || lo + c->lb < t->lb) t->lb = lo + c->lb;
            if (!any || hi + c->ub > t->ub) t->ub = hi + c->ub;
            any = 1;
        }
        if (c->size == 0) continue;
        MPI_Count n = blen * reps;
        t->size += n * c->size;
        t->ext_size += n * c->ext_size;
        t->nelems += n * c->nelems;
        if (!any_data || lo + c->true_lb < t->true_lb) t->true_lb = lo + c->true_lb;
        if (!any_data || hi + c->true_ub > t->true_ub) t->true_ub = hi + c->true_ub;
        /* Dense if the copies of c follow one another without gaps, in type-map order. */
        if (!c->dense || (blen > 1 && ex != c->size) || (reps > 1 && step != (MPI_Aint)(blen * c->size)) ||
            (any_data && disp + c->true_lb != next))
            t->dense = 0;
        next = disp + c->true_lb + (MPI_Aint)(n * c->size);
        if (!any_data) t->basic = c->basic;
        else if (t->basic != c->basic) mixed = 1;
        any_data = 1;
    }
    if (mixed) t->basic = NULL;
}

/* Record the constructor of t, with room for nargs integer, address or count arguments
 * and ntypes datatypes. A large-count constructor stores every count and address in
 * counts; the others store counts in ints and addresses in addrs (Section 5.1.13). */
static int type_set_combiner(struct dtype *t, int combiner, int large, MPI_Count nargs, MPI_Count ntypes) {
    size_t n = nargs > 0 ? (size_t)nargs : 1, m = ntypes > 0 ? (size_t)ntypes : 1;
    t->combiner = combiner;
    t->large = large;
    t->ints = (int *)malloc(n * sizeof(int));
    t->addrs = (MPI_Aint *)malloc(n * sizeof(MPI_Aint));
    t->counts = (MPI_Count *)malloc(n * sizeof(MPI_Count));
    t->types = (MPI_Datatype *)malloc(m * sizeof(MPI_Datatype));
    return t->ints && t->addrs && t->counts && t->types ? MPI_SUCCESS : MPI_ERR_NO_MEM;
}
/* An argument that is an int in both kinds of constructor, such as ndims or order. */
static void put_int(struct dtype *t, MPI_Count v) { t->ints[t->ni++] = (int)v; }
static void put_count(struct dtype *t, MPI_Count v) {
    if (t->large) t->counts[t->nc++] = v; else t->ints[t->ni++] = (int)v;
}
static void put_addr(struct dtype *t, MPI_Count v) {
    if (t->large) t->counts[t->nc++] = v; else t->addrs[t->na++] = (MPI_Aint)v;
}
static void put_type(struct dtype *t, struct dtype *c) { t->types[t->nd++] = c->handle; type_ref(c); }

static MPI_Count get_type_size(MPI_Datatype type) { struct dtype *t = type_get(type); return t ? t->size : 0; }
static MPI_Aint get_type_extent(MPI_Datatype type) { struct dtype *t = type_get(type); return t ? t->ub - t->lb : 0; }

/* Visit the data of count copies of t at base, in type-map order, as runs of contiguous
 * bytes. fn gets the address and length of each run, and the basic type of its elements
 * if they all have the same one. With by_element set, every run holds elements of one
 * basic type. The visit stops when fn returns nonzero. The addresses are computed as
 * integers: with MPI_BOTTOM, a null pointer, the displacements are absolute addresses,
 * and adding them to a null pointer is undefined behaviour. */
struct walk {
    int (*fn)(struct walk *w, char *addr, MPI_Count bytes, struct dtype *basic);
    int by_element;
    int to_packed;     /* copy from the buffer into packed, or back */
    char *packed;
    MPI_Count pos, limit;
    int err;
};
static int walk_copies(struct walk *w, struct dtype *t, intptr_t base, MPI_Count count);
static int walk_one(struct walk *w, struct dtype *t, intptr_t base) {
    if (t->dense && (t->basic || !w->by_element)) return w->fn(w, (char *)(base + t->true_lb), t->size, t->basic);
    if (t->layout == LAYOUT_VECTOR) {
        for (MPI_Count i = 0; i < t->count; i++)
            if (walk_copies(w, t->children[0], base + (MPI_Aint)i * t->stride, t->blocklen)) return 1;
    } else if (t->layout == LAYOUT_BLOCKS) {
        for (MPI_Count j = 0; j < t->nblocks; j++)
            if (walk_copies(w, t->children[j], base + t->disps[j], t->blens[j])) return 1;
    }
    return 0;
}
static int walk_copies(struct walk *w, struct dtype *t, intptr_t base, MPI_Count count) {
    if (t->size == 0 || count == 0) return 0;
    MPI_Aint ex = t->ub - t->lb;
    if (t->dense && ex == t->size && (t->basic || !w->by_element))
        return w->fn(w, (char *)(base + t->true_lb), count * t->size, t->basic);
    for (MPI_Count i = 0; i < count; i++)
        if (walk_one(w, t, base + (MPI_Aint)i * ex)) return 1;
    return 0;
}

static int copy_run(struct walk *w, char *addr, MPI_Count bytes, struct dtype *basic) {
    (void)basic;
    MPI_Count n = bytes < w->limit - w->pos ? bytes : w->limit - w->pos;
    if (n > 0) {
        if (w->to_packed) memcpy(w->packed + w->pos, addr, (size_t)n);
        else memcpy(addr, w->packed + w->pos, (size_t)n);
    }
    w->pos += n;
    return w->pos >= w->limit;
}

/* Pack count copies of t at buf into packed, stopping after limit bytes. Return the bytes
 * packed. */
static MPI_Count type_pack(const void *buf, MPI_Count count, struct dtype *t, void *packed, MPI_Count limit) {
    struct walk w = { copy_run, 0, 1, (char *)packed, 0, limit, MPI_SUCCESS };
    if (limit > 0) walk_copies(&w, t, (intptr_t)buf, count);
    return w.pos;
}
/* Unpack the first bytes of packed into count copies of t at buf. */
static void type_unpack(const void *packed, MPI_Count bytes, void *buf, MPI_Count count, struct dtype *t) {
    struct walk w = { copy_run, 0, 0, (char *)(uintptr_t)packed, 0, bytes, MPI_SUCCESS };
    if (bytes > 0) walk_copies(&w, t, (intptr_t)buf, count);
}

/* Whether count copies of t are one run of bytes starting at the true lower bound. */
static int type_is_run(const struct dtype *t, MPI_Count count) {
    return t->dense && (count <= 1 || t->ub - t->lb == t->size);
}

/* Copy count copies of stype at sbuf into rcount copies of rtype at rbuf, as a message
 * from one process to itself would: the data go through the type maps, so a datatype with
 * gaps, such as MPI_DOUBLE_INT, works. The buffers may overlap. If the data do not fit
 * into the receive buffer, the part that fits is copied and MPI_ERR_TRUNCATE returned. */
static int typed_copy(const void *sbuf, MPI_Count scount, MPI_Datatype stype, void *rbuf, MPI_Count rcount, MPI_Datatype rtype) {
    if (scount < 0 || rcount < 0) return MPI_ERR_COUNT;
    if (scount == 0) return MPI_SUCCESS;
    struct dtype *s = type_get(stype), *r = rcount > 0 ? type_get(rtype) : NULL;
    if (!s || (rcount > 0 && !r)) return MPI_ERR_TYPE;
    MPI_Count bytes = scount * s->size, room = r ? rcount * r->size : 0;
    int err = bytes > room ? MPI_ERR_TRUNCATE : MPI_SUCCESS;
    if (bytes > room) bytes = room;
    if (bytes == 0 || (sbuf == rbuf && s == r)) return err;
    if (type_is_run(s, scount) && type_is_run(r, rcount)) {
        memmove((void *)((intptr_t)rbuf + r->true_lb), (const void *)((intptr_t)sbuf + s->true_lb), (size_t)bytes);
        return err;
    }
    void *tmp = malloc((size_t)bytes);
    if (!tmp) return MPI_ERR_NO_MEM;
    type_pack(sbuf, scount, s, tmp, bytes);
    type_unpack(tmp, bytes, rbuf, rcount, r);
    free(tmp);
    return err;
}

/* The number of basic elements in the first bytes of the packed data of t, or -1 if the
 * bytes end inside a basic element (Section 5.1.11). */
static MPI_Count elements_in(struct dtype *t, MPI_Count bytes);
static MPI_Count elements_in_part(struct dtype *t, MPI_Count bytes) { /* bytes < t->size */
    if (bytes == 0) return 0;
    if (t->layout == LAYOUT_BASIC) return -1;
    if (t->layout == LAYOUT_VECTOR) return elements_in(t->children[0], bytes);
    MPI_Count n = 0;
    for (MPI_Count j = 0; j < t->nblocks; j++) {
        struct dtype *c = t->children[j];
        MPI_Count b = t->blens[j] * c->size;
        if (bytes < b) {
            MPI_Count part = elements_in(c, bytes);
            return part < 0 ? -1 : n + part;
        }
        n += t->blens[j] * c->nelems;
        bytes -= b;
    }
    return n;
}
static MPI_Count elements_in(struct dtype *t, MPI_Count bytes) {
    if (t->size == 0) return 0;
    MPI_Count part = elements_in_part(t, bytes % t->size);
    return part < 0 ? -1 : bytes / t->size * t->nelems + part;
}
/* The number of packed bytes of the first n basic elements of t. */
static MPI_Count bytes_of_elements(struct dtype *t, MPI_Count n);
static MPI_Count bytes_of_elements_part(struct dtype *t, MPI_Count n) { /* n < t->nelems */
    if (n == 0 || t->layout == LAYOUT_BASIC) return 0;
    if (t->layout == LAYOUT_VECTOR) return bytes_of_elements(t->children[0], n);
    MPI_Count bytes = 0;
    for (MPI_Count j = 0; j < t->nblocks; j++) {
        struct dtype *c = t->children[j];
        MPI_Count e = t->blens[j] * c->nelems;
        if (n < e) return bytes + bytes_of_elements(c, n);
        bytes += t->blens[j] * c->size;
        n -= e;
    }
    return bytes;
}
static MPI_Count bytes_of_elements(struct dtype *t, MPI_Count n) {
    if (t->nelems == 0) return 0;
    return n / t->nelems * t->size + bytes_of_elements_part(t, n % t->nelems);
}

/* --- The "external32" representation (MPI-5.0 Section 14.5.2) --- */
/* Integers and floating-point numbers are big-endian. An integer whose external size
 * differs from its native size (long, wchar_t, and MPI_Aint on 32-bit targets) keeps its
 * least significant bytes, extended by its sign. long double becomes an IEEE binary128;
 * the conversion supports the three formats in use: binary128 itself (aarch64 Linux,
 * wasm32), the x87 80-bit format (x86), and long double equal to double (macOS on arm64,
 * Windows). A conversion to a narrower format truncates. */
#if LDBL_MANT_DIG == 113 || LDBL_MANT_DIG == 64 || LDBL_MANT_DIG == 53
#define LONG_DOUBLE_EXTERNAL 1
#else
#define LONG_DOUBLE_EXTERNAL 0
#endif

static int host_is_little_endian(void) {
    const uint16_t one = 1;
    return *(const unsigned char *)&one == 1;
}
/* Copy n bytes from native to big-endian order, or back. */
static void swap_to_big_endian(unsigned char *dst, const unsigned char *src, size_t n) {
    if (!host_is_little_endian()) { memcpy(dst, src, n); return; }
    for (size_t i = 0; i < n; i++) dst[i] = src[n - 1 - i];
}
static void put_be64(unsigned char *p, uint64_t v) {
    for (int i = 7; i >= 0; i--) { p[i] = (unsigned char)v; v >>= 8; }
}
static uint64_t get_be64(const unsigned char *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = v << 8 | p[i];
    return v;
}

static void long_double_to_external(unsigned char *ext, const unsigned char *native) {
#if LDBL_MANT_DIG == 113
    swap_to_big_endian(ext, native, 16);
#elif LDBL_MANT_DIG == 64
    /* x87: a 64-bit significand with an explicit integer bit, then sign and exponent. The
     * exponent has the bias of binary128. */
    uint64_t sig, frac;
    uint16_t sign_exp;
    memcpy(&sig, native, 8);
    memcpy(&sign_exp, native + 8, 2);
    frac = sig & 0x7fffffffffffffffULL;
    put_be64(ext, (uint64_t)sign_exp << 48 | frac >> 15);
    put_be64(ext + 8, frac << 49);
#elif LDBL_MANT_DIG == 53
    uint64_t bits, frac;
    memcpy(&bits, native, 8);
    frac = bits & 0xfffffffffffffULL;
    int e = (int)(bits >> 52 & 0x7ff), qe;
    if (e == 0x7ff) qe = 0x7fff;
    else if (e == 0 && frac == 0) qe = 0;
    else {
        if (e == 0) { /* a subnormal double is a normal binary128 */
            e = 1;
            while (!(frac >> 52)) { frac <<= 1; e--; }
            frac &= 0xfffffffffffffULL;
        }
        qe = e - 1023 + 16383;
    }
    put_be64(ext, (bits >> 63) << 63 | (uint64_t)qe << 48 | frac >> 4);
    put_be64(ext + 8, frac << 60);
#else
    (void)ext; (void)native;
#endif
}

static void long_double_from_external(unsigned char *native, const unsigned char *ext) {
#if LDBL_MANT_DIG == 113
    swap_to_big_endian(native, ext, 16);
#elif LDBL_MANT_DIG == 64
    uint64_t hi = get_be64(ext), lo = get_be64(ext + 8);
    uint16_t sign_exp = (uint16_t)(hi >> 48);
    uint64_t sig = (hi & 0xffffffffffffULL) << 15 | lo >> 49;
    if (sign_exp & 0x7fff) sig |= 1ULL << 63;
    memset(native, 0, sizeof(long double));
    memcpy(native, &sig, 8);
    memcpy(native + 8, &sign_exp, 2);
#elif LDBL_MANT_DIG == 53
    uint64_t hi = get_be64(ext), lo = get_be64(ext + 8);
    uint64_t frac = (hi & 0xffffffffffffULL) << 4 | lo >> 60, bits;
    int qe = (int)(hi >> 48 & 0x7fff), e = qe - 16383 + 1023;
    if (qe == 0x7fff) bits = 0x7ffULL << 52 | (frac ? frac : (lo != 0)); /* infinity or NaN */
    else if (qe == 0 || e < -51) bits = 0;                                  /* too small */
    else if (e >= 0x7ff) bits = 0x7ffULL << 52;                            /* too large */
    else if (e <= 0) bits = (frac | 1ULL << 52) >> (1 - e);                /* subnormal */
    else bits = (uint64_t)e << 52 | frac;
    bits |= (hi >> 63) << 63;
    memcpy(native, &bits, 8);
#else
    (void)native; (void)ext;
#endif
}

/* Convert one part of a basic element of kind ext between native (nsize bytes) and
 * external (esize bytes). */
static void convert_external(int to_external, enum ext_kind ext, unsigned char *native, size_t nsize, unsigned char *external, size_t esize) {
    unsigned char be[16];
    switch (ext) {
    case EXT_BYTES:
        if (to_external) memcpy(external, native, esize); else memcpy(native, external, nsize);
        break;
    case EXT_FLOAT:
        if (to_external) swap_to_big_endian(external, native, esize); else swap_to_big_endian(native, external, nsize);
        break;
    case EXT_LONG_DOUBLE:
        if (to_external) long_double_to_external(external, native); else long_double_from_external(native, external);
        break;
    case EXT_SIGNED:
    case EXT_UNSIGNED: {
        int negative;
        if (to_external) {
            swap_to_big_endian(be, native, nsize);
            negative = ext == EXT_SIGNED && (be[0] & 0x80);
            if (esize <= nsize) memcpy(external, be + (nsize - esize), esize);
            else { memset(external, negative ? 0xff : 0, esize - nsize); memcpy(external + (esize - nsize), be, nsize); }
        } else {
            negative = ext == EXT_SIGNED && (external[0] & 0x80);
            if (nsize <= esize) memcpy(be, external + (esize - nsize), nsize);
            else { memset(be, negative ? 0xff : 0, nsize - esize); memcpy(be + (nsize - esize), external, esize); }
            swap_to_big_endian(native, be, nsize);
        }
        break;
    }
    }
}

static int external_run(struct walk *w, char *addr, MPI_Count bytes, struct dtype *b) {
    if (b->ext == EXT_LONG_DOUBLE && !LONG_DOUBLE_EXTERNAL) { w->err = MPI_ERR_TYPE; return 1; }
    size_t nsize = (size_t)(b->size / b->parts), esize = (size_t)(b->ext_size / b->parts);
    MPI_Count n = bytes / b->size * b->parts;
    for (MPI_Count k = 0; k < n; k++) {
        convert_external(w->to_packed, b->ext, (unsigned char *)addr + k * nsize, nsize,
                         (unsigned char *)w->packed + w->pos, esize);
        w->pos += (MPI_Count)esize;
    }
    return 0;
}

int mpi_fortran_in_place_ = 0; int mpipriv1_ = 0; int mpifcmb1_ = 0; int mpi_fortran_bottom_ = 0;
static int is_in_place(const void *buf) { return (buf == MPI_IN_PLACE || buf == &mpi_fortran_in_place_ || buf == &mpipriv1_ || buf == &mpifcmb1_); }

/* Because every communicator has one process, rank 0 is the only valid root of a rooted
 * collective. MPI_ROOT and MPI_PROC_NULL are not valid either, because the stub has no
 * intercommunicators (MPI_Comm_test_inter always gives false). The check must come
 * before any buffer is read: a process that is not the root may pass a NULL send
 * buffer, and mpi4py's pickle-based scatter does exactly that. */
#define CHECK_ROOT(root) do { if ((root) != 0) return MPI_ERR_ROOT; } while (0)

/* The address bytes past buf, computed as an integer because buf may be MPI_BOTTOM. */
#define BUF_AT(buf, bytes) ((void *)((intptr_t)(buf) + (MPI_Aint)(bytes)))

#define DUMMY_REQUEST_ID 999999
#define MAX_PERSIST_REQ 2048
#define PERSIST_ID_OFFSET 100000 

/* One side, send or receive, of a neighbourhood collective. Block i holds nbr_count(s, i)
 * elements of type nbr_type(s, i) and starts nbr_offset(s, i) bytes into buf. The fields
 * left NULL fall back to the fixed count and type; the offset then follows from the
 * displacements in elements, or from i * count * extent. */
struct nbr_side {
    const void *buf;
    MPI_Count count;
    MPI_Datatype type;
    const int *counts_i; const MPI_Count *counts_c;
    const int *displs_i; const MPI_Aint *displs_c;
    const MPI_Datatype *types; /* alltoallw: displs_c are in bytes */
    int same_block;            /* allgather send side: every block is the whole buffer */
};

/* The collectives that coll_type 8 runs at MPI_Start. */
enum coll_kind {
    COLL_BARRIER, COLL_BCAST, COLL_GATHER, COLL_GATHERV, COLL_SCATTER, COLL_SCATTERV,
    COLL_ALLGATHER, COLL_ALLGATHERV, COLL_ALLTOALL, COLL_ALLTOALLV, COLL_ALLTOALLW,
    COLL_REDUCE, COLL_ALLREDUCE, COLL_REDUCE_SCATTER, COLL_REDUCE_SCATTER_BLOCK, COLL_SCAN, COLL_EXSCAN
};

/* A persistent request. coll_type 101 and 102 are a send and a receive, 103 and 104 a
 * partitioned send and receive, 7 a neighbourhood collective, and 8 any other collective. */
typedef struct {
    int active; int coll_type; const void *sendbuf; void *recvbuf;
    MPI_Count sendcount; MPI_Count recvcount; MPI_Datatype sendtype; MPI_Datatype recvtype;
    MPI_Op op; int root; int tag; MPI_Comm comm;
    enum coll_kind kind; MPI_Aint sdispl, rdispl; /* coll_type 8 */
    int started; /* coll_type 7, 8, 103 and 104: started, and not yet completed by a wait or test */
    /* coll_type 103 and 104: */
    int partitions;
    unsigned long seq;    /* the order of the initialization calls, for matching */
    int partner;          /* the slot of the matched request, or 0 */
    unsigned char *marks; /* per partition: marked ready (send) or arrived (receive) */
    char *packed;         /* send: the packed message */
    int delivered;        /* send: the receive has taken every partition since MPI_Start */
    MPI_Request p2p_req;
    int synchronous; /* a persistent synchronous send */
    struct nbr_side nbr_send, nbr_recv; /* coll_type 7: a neighbourhood collective */
    struct dtype *held[2]; /* the datatypes the request keeps until MPI_Request_free */
    struct dtype **held_list; int nheld; /* the per-neighbour datatypes of an alltoallw */
} PersistReq;
static PersistReq persist_queue[MAX_PERSIST_REQ];

static int create_persist_req(void) {
    for (int i = 1; i < MAX_PERSIST_REQ; i++) if (!persist_queue[i].active) return i;
    return 0;
}

#define P_REQ_ALLOC(rid_var, req_ptr) \
    int rid_var = create_persist_req(); \
    if (rid_var > 0 && req_ptr) *req_ptr = (MPI_Request)(intptr_t)(rid_var + PERSIST_ID_OFFSET); \
    else if (req_ptr) *req_ptr = MPI_REQUEST_NULL; \
    PersistReq *r = (rid_var > 0) ? &persist_queue[rid_var] : NULL; \
    if (r) { r->active = 1; r->started = 0; r->held[0] = r->held[1] = NULL; r->held_list = NULL; r->nheld = 0; }

/* A persistent request keeps a reference to the datatypes it uses, so that the user may
 * free them before the request (MPI-5.0 Section 5.1.9). MPI_Request_free releases them. */
static void persist_hold(PersistReq *r, MPI_Datatype a, MPI_Datatype b) {
    r->held[0] = type_get(a);
    r->held[1] = type_get(b);
    for (int k = 0; k < 2; k++) if (r->held[k]) type_ref(r->held[k]);
}

/* Entry 0 of an array argument of a collective, or dflt if the array is absent. Every
 * communicator of the stub, and the remote group of every intercommunicator, has one
 * process, so entry 0 is the only entry. */
#define FIRST(array, dflt) ((array) ? (array)[0] : (dflt))

/* Create a persistent collective (MPI-5.0 Section 6.13). The standard binds the arguments
 * at the initialization call and forbids changing the arrays until the request is freed,
 * so the request keeps a copy of the arguments, with entry 0 of each array. */
static int coll_persist(enum coll_kind kind, const void *sendbuf, MPI_Count sendcount, MPI_Aint sdispl, MPI_Datatype sendtype,
                        void *recvbuf, MPI_Count recvcount, MPI_Aint rdispl, MPI_Datatype recvtype,
                        MPI_Op op, int root, MPI_Comm comm, MPI_Request *request) {
    if (!request) return MPI_ERR_REQUEST;
    P_REQ_ALLOC(id, request);
    if (!r) return MPI_ERR_INTERN;
    r->coll_type = 8;
    r->kind = kind;
    r->sendbuf = sendbuf; r->sendcount = sendcount; r->sdispl = sdispl; r->sendtype = sendtype;
    r->recvbuf = recvbuf; r->recvcount = recvcount; r->rdispl = rdispl; r->recvtype = recvtype;
    r->op = op; r->root = root; r->comm = comm;
    persist_hold(r, sendtype, recvtype);
    return MPI_SUCCESS;
}

/* Run a persistent collective through its blocking large-count form, with the stored
 * entries as one-element arrays. */
static int coll_run(PersistReq *r) {
    switch (r->kind) {
    case COLL_BARRIER: return MPI_Barrier(r->comm);
    case COLL_BCAST: return MPI_Bcast_c(r->recvbuf, r->recvcount, r->recvtype, r->root, r->comm);
    case COLL_GATHER: return MPI_Gather_c(r->sendbuf, r->sendcount, r->sendtype, r->recvbuf, r->recvcount, r->recvtype, r->root, r->comm);
    case COLL_GATHERV: return MPI_Gatherv_c(r->sendbuf, r->sendcount, r->sendtype, r->recvbuf, &r->recvcount, &r->rdispl, r->recvtype, r->root, r->comm);
    case COLL_SCATTER: return MPI_Scatter_c(r->sendbuf, r->sendcount, r->sendtype, r->recvbuf, r->recvcount, r->recvtype, r->root, r->comm);
    case COLL_SCATTERV: return MPI_Scatterv_c(r->sendbuf, &r->sendcount, &r->sdispl, r->sendtype, r->recvbuf, r->recvcount, r->recvtype, r->root, r->comm);
    case COLL_ALLGATHER: return MPI_Allgather_c(r->sendbuf, r->sendcount, r->sendtype, r->recvbuf, r->recvcount, r->recvtype, r->comm);
    case COLL_ALLGATHERV: return MPI_Allgatherv_c(r->sendbuf, r->sendcount, r->sendtype, r->recvbuf, &r->recvcount, &r->rdispl, r->recvtype, r->comm);
    case COLL_ALLTOALL: return MPI_Alltoall_c(r->sendbuf, r->sendcount, r->sendtype, r->recvbuf, r->recvcount, r->recvtype, r->comm);
    case COLL_ALLTOALLV: return MPI_Alltoallv_c(r->sendbuf, &r->sendcount, &r->sdispl, r->sendtype, r->recvbuf, &r->recvcount, &r->rdispl, r->recvtype, r->comm);
    case COLL_ALLTOALLW: return MPI_Alltoallw_c(r->sendbuf, &r->sendcount, &r->sdispl, &r->sendtype, r->recvbuf, &r->recvcount, &r->rdispl, &r->recvtype, r->comm);
    case COLL_REDUCE: return MPI_Reduce_c(r->sendbuf, r->recvbuf, r->recvcount, r->recvtype, r->op, r->root, r->comm);
    case COLL_ALLREDUCE: return MPI_Allreduce_c(r->sendbuf, r->recvbuf, r->recvcount, r->recvtype, r->op, r->comm);
    case COLL_REDUCE_SCATTER: return MPI_Reduce_scatter_c(r->sendbuf, r->recvbuf, &r->recvcount, r->recvtype, r->op, r->comm);
    case COLL_REDUCE_SCATTER_BLOCK: return MPI_Reduce_scatter_block_c(r->sendbuf, r->recvbuf, r->recvcount, r->recvtype, r->op, r->comm);
    case COLL_SCAN: return MPI_Scan_c(r->sendbuf, r->recvbuf, r->recvcount, r->recvtype, r->op, r->comm);
    case COLL_EXSCAN: return MPI_Exscan_c(r->sendbuf, r->recvbuf, r->recvcount, r->recvtype, r->op, r->comm);
    }
    return MPI_ERR_INTERN;
}

static void set_status_count(MPI_Status *status, MPI_Count count_in_bytes) {
    if (status && status != MPI_STATUS_IGNORE) {
        safe_memcpy(&status->MPI_internal[0], &count_in_bytes, sizeof(MPI_Count));
    }
}

/* MPI_Status.MPI_internal holds the byte count, an MPI_Count, in entries 0 and 1, and
 * the cancelled flag in entry 2. */
#define STATUS_CANCELLED_IDX 2
_Static_assert(sizeof(MPI_Count) <= 2 * sizeof(int), "byte count must fit in MPI_internal[0..1]");

/* Set every field of a status, so that no caller reads uninitialised memory. */
static void set_status(MPI_Status *status, int source, int tag, MPI_Count count_in_bytes, int cancelled) {
    if (status && status != MPI_STATUS_IGNORE) {
        status->MPI_SOURCE = source; status->MPI_TAG = tag; status->MPI_ERROR = MPI_SUCCESS;
        set_status_count(status, count_in_bytes);
        status->MPI_internal[STATUS_CANCELLED_IDX] = cancelled;
    }
}
/* Set the empty status that Section 3.7.3 of the MPI standard defines: source
 * MPI_ANY_SOURCE, tag MPI_ANY_TAG, a count of zero and a cleared cancelled flag. */
static void set_empty_status(MPI_Status *status) { set_status(status, MPI_ANY_SOURCE, MPI_ANY_TAG, 0, 0); }

static MPI_Count get_status_count_impl(const MPI_Status *status) {
    MPI_Count count_in_bytes = 0;
    if (status && status != MPI_STATUS_IGNORE) safe_memcpy(&count_in_bytes, &status->MPI_internal[0], sizeof(MPI_Count));
    return count_in_bytes;
}

/* --- Point-to-point messages --- */
/* A send copies its data into a message at once, so the send buffer can be reused as soon
 * as the call returns. The message goes to the first posted receive that matches it, or
 * else to the end of the queue of unexpected messages. A receive takes the first matching
 * message in that queue, or else waits at the end of the queue of posted receives. Both
 * queues keep their order, so messages that match the same receive arrive in the order
 * they were sent (MPI-5.0 Section 3.5). With one process, every match happens when a send
 * or a receive is posted. A request that is still pending when its call returns can be
 * completed only by a later call of the program, never by waiting, so a wait on it fails
 * where a real MPI would block forever.
 *
 * A message holds the data packed: the send packs them by the type map of its datatype,
 * and the receive unpacks them by the type map of its own. */
struct p2p_msg {
    MPI_Comm comm;
    int tag;
    char *data;
    MPI_Count bytes;
    int send_req;          /* index of the send request while it is pending or not yet finished, or -1 */
    struct p2p_msg *next;
};
static struct p2p_msg *unexpected_head = NULL, *unexpected_tail = NULL;

enum p2p_kind { P2P_UNUSED, P2P_SEND, P2P_RECV };
struct p2p_req {
    enum p2p_kind kind;
    int complete, cancelled, freed;
    /* The result, once complete. */
    int source, tag, error;
    MPI_Count bytes;
    /* A receive, which holds a reference to its datatype until it is complete. */
    void *buf;
    MPI_Count count;
    struct dtype *type;
    MPI_Count capacity;
    MPI_Comm comm;
    int want_tag;
    /* A send whose message has not been received yet. */
    struct p2p_msg *msg;
};
/* The request with index i has the handle P2P_REQ_OFFSET + i, below PERSIST_ID_OFFSET. */
#define P2P_REQ_OFFSET HANDLE_OFFSET
#define MAX_P2P_REQS (PERSIST_ID_OFFSET - P2P_REQ_OFFSET)
static struct p2p_req *p2p_reqs = NULL;
static int num_p2p_reqs = 0, p2p_reqs_cap = 0, next_p2p_req = 0;
/* Indices of the posted receives, oldest first. */
static int *posted_recvs = NULL;
static int num_posted = 0, posted_cap = 0;
/* Messages taken by MPI_Mprobe or MPI_Improbe; the handle of entry i is
 * MESSAGE_OFFSET + i. */
#define MESSAGE_OFFSET HANDLE_OFFSET
static struct p2p_msg **matched_msgs = NULL;
static int num_matched = 0, matched_cap = 0;

static int p2p_req_alloc(enum p2p_kind kind) {
    /* Reuse a free entry, searching from the one after the last allocated, so that a
     * handle is not reused at once. */
    int i = -1;
    for (int k = 0; k < num_p2p_reqs && i < 0; k++) {
        int j = (next_p2p_req + k) % num_p2p_reqs;
        if (p2p_reqs[j].kind == P2P_UNUSED) i = j;
    }
    if (i < 0) {
        if (num_p2p_reqs == MAX_P2P_REQS) return -1;
        if (grow_array((void **)&p2p_reqs, &p2p_reqs_cap, num_p2p_reqs + 1, sizeof(*p2p_reqs)) != MPI_SUCCESS) return -1;
        i = num_p2p_reqs++;
    }
    next_p2p_req = i + 1;
    memset(&p2p_reqs[i], 0, sizeof(p2p_reqs[i]));
    p2p_reqs[i].kind = kind;
    return i;
}

static struct p2p_req *p2p_lookup(MPI_Request request, int *index) {
    int i = (int)(intptr_t)request - P2P_REQ_OFFSET;
    if (i < 0 || i >= num_p2p_reqs || p2p_reqs[i].kind == P2P_UNUSED) return NULL;
    if (index) *index = i;
    return &p2p_reqs[i];
}

static void p2p_release(int i) {
    if (p2p_reqs[i].msg) p2p_reqs[i].msg->send_req = -1;
    type_release(p2p_reqs[i].type);
    p2p_reqs[i].type = NULL;
    p2p_reqs[i].kind = P2P_UNUSED;
}

/* Copy message m into the receive with index r, complete the receive and, if it is still
 * pending, the send of m, and free m. */
static void p2p_deliver(struct p2p_msg *m, int r) {
    struct p2p_req *recv = &p2p_reqs[r];
    MPI_Count n = m->bytes < recv->capacity ? m->bytes : recv->capacity;
    type_unpack(m->data, n, recv->buf, recv->count, recv->type);
    type_release(recv->type);
    recv->type = NULL;
    recv->bytes = n;
    recv->source = 0;
    recv->tag = m->tag;
    recv->error = m->bytes > recv->capacity ? MPI_ERR_TRUNCATE : MPI_SUCCESS;
    recv->complete = 1;
    if (m->send_req >= 0) {
        struct p2p_req *send = &p2p_reqs[m->send_req];
        send->complete = 1;
        send->msg = NULL;
        if (send->freed) p2p_release(m->send_req);
    }
    free(m->data);
    free(m);
    if (recv->freed) p2p_release(r);
}

static int p2p_matches(const struct p2p_msg *m, MPI_Comm comm, int tag) {
    return m->comm == comm && (tag == MPI_ANY_TAG || tag == m->tag);
}

/* Remove and return the oldest unexpected message that matches, or return NULL. With
 * take == 0, return it without removing it. */
static struct p2p_msg *p2p_find_unexpected(MPI_Comm comm, int tag, int take) {
    struct p2p_msg *prev = NULL;
    for (struct p2p_msg *m = unexpected_head; m; prev = m, m = m->next) {
        if (!p2p_matches(m, comm, tag)) continue;
        if (take) {
            if (prev) prev->next = m->next; else unexpected_head = m->next;
            if (unexpected_tail == m) unexpected_tail = prev;
            m->next = NULL;
        }
        return m;
    }
    return NULL;
}

/* The checks of the arguments that select a message (MPI-5.0 Section 3.2.3). The only
 * rank is 0. */
static int p2p_check(MPI_Comm comm, MPI_Count count, int rank, int tag, int is_recv) {
    CHECK_COMM(comm);
    if (count < 0) return MPI_ERR_COUNT;
    if (rank != 0 && rank != MPI_PROC_NULL && !(is_recv && rank == MPI_ANY_SOURCE)) return MPI_ERR_RANK;
    if ((tag < 0 || tag > 32767) && !(is_recv && tag == MPI_ANY_TAG)) return MPI_ERR_TAG;
    return MPI_SUCCESS;
}

static MPI_Request p2p_handle(int i) { return (MPI_Request)(intptr_t)(P2P_REQ_OFFSET + i); }

/* Post a send and store its request in *request. A synchronous send stays pending until a
 * receive takes its message; any other send is complete at once. */
static int p2p_send(const void *buf, MPI_Count count, MPI_Datatype type, int dest, int tag, MPI_Comm comm, int synchronous, MPI_Request *request) {
    int err = p2p_check(comm, count, dest, tag, 0);
    if (err != MPI_SUCCESS) return err;
    struct dtype *t = type_get(type);
    if (!t) return MPI_ERR_TYPE;
    int s = p2p_req_alloc(P2P_SEND);
    if (s < 0) return MPI_ERR_NO_MEM;
    p2p_reqs[s].tag = tag;
    *request = p2p_handle(s);
    if (dest == MPI_PROC_NULL) { p2p_reqs[s].complete = 1; return MPI_SUCCESS; }
    struct p2p_msg *m = (struct p2p_msg *)calloc(1, sizeof(*m));
    MPI_Count bytes = count * t->size;
    char *data = (char *)malloc(bytes > 0 ? (size_t)bytes : 1);
    if (!m || !data) { free(m); free(data); p2p_release(s); *request = MPI_REQUEST_NULL; return MPI_ERR_NO_MEM; }
    type_pack(buf, count, t, data, bytes);
    m->comm = comm; m->tag = tag; m->data = data; m->bytes = bytes; m->send_req = s;
    p2p_reqs[s].msg = m;
    p2p_reqs[s].complete = !synchronous;
    for (int k = 0; k < num_posted; k++) {
        int r = posted_recvs[k];
        if (p2p_reqs[r].comm != comm || !(p2p_reqs[r].want_tag == MPI_ANY_TAG || p2p_reqs[r].want_tag == tag)) continue;
        memmove(&posted_recvs[k], &posted_recvs[k + 1], (size_t)(num_posted - k - 1) * sizeof(int));
        num_posted--;
        p2p_deliver(m, r);
        return MPI_SUCCESS;
    }
    if (unexpected_tail) unexpected_tail->next = m; else unexpected_head = m;
    unexpected_tail = m;
    return MPI_SUCCESS;
}

/* Create a receive request into buf. It is not posted yet. The datatype must be valid. */
static int p2p_recv_alloc(void *buf, MPI_Count count, MPI_Datatype type, int tag, MPI_Comm comm, MPI_Request *request) {
    int r = p2p_req_alloc(P2P_RECV);
    if (r < 0) return -1;
    struct p2p_req *recv = &p2p_reqs[r];
    recv->buf = buf;
    recv->count = count;
    recv->type = type_get(type);
    type_ref(recv->type);
    recv->capacity = count * recv->type->size;
    recv->comm = comm;
    recv->want_tag = tag;
    *request = p2p_handle(r);
    return r;
}

/* Complete a receive from MPI_PROC_NULL: source MPI_PROC_NULL, tag MPI_ANY_TAG and no data
 * (MPI-5.0 Section 3.10). */
static void p2p_complete_proc_null(int r) {
    p2p_reqs[r].source = MPI_PROC_NULL;
    p2p_reqs[r].tag = MPI_ANY_TAG;
    p2p_reqs[r].complete = 1;
}

/* Post a receive and store its request in *request. */
static int p2p_recv(void *buf, MPI_Count count, MPI_Datatype type, int source, int tag, MPI_Comm comm, MPI_Request *request) {
    int err = p2p_check(comm, count, source, tag, 1);
    if (err != MPI_SUCCESS) return err;
    if (!type_get(type)) return MPI_ERR_TYPE;
    int r = p2p_recv_alloc(buf, count, type, tag, comm, request);
    if (r < 0) return MPI_ERR_NO_MEM;
    if (source == MPI_PROC_NULL) { p2p_complete_proc_null(r); return MPI_SUCCESS; }
    struct p2p_msg *m = p2p_find_unexpected(comm, tag, 1);
    if (m) { p2p_deliver(m, r); return MPI_SUCCESS; }
    if (grow_array((void **)&posted_recvs, &posted_cap, num_posted + 1, sizeof(int)) != MPI_SUCCESS) {
        p2p_release(r);
        *request = MPI_REQUEST_NULL;
        return MPI_ERR_NO_MEM;
    }
    posted_recvs[num_posted++] = r;
    return MPI_SUCCESS;
}

/* Cancel a pending send or receive (MPI-5.0 Section 3.8.4). A receive can be cancelled
 * while it is posted, and a send while no receive has taken its message. */
static void p2p_cancel(int i) {
    struct p2p_req *r = &p2p_reqs[i];
    if (r->kind == P2P_RECV && !r->complete) {
        for (int k = 0; k < num_posted; k++) {
            if (posted_recvs[k] != i) continue;
            memmove(&posted_recvs[k], &posted_recvs[k + 1], (size_t)(num_posted - k - 1) * sizeof(int));
            num_posted--;
            break;
        }
        type_release(r->type);
        r->type = NULL;
    } else if (r->kind == P2P_SEND && r->msg) {
        struct p2p_msg *prev = NULL, *m = unexpected_head;
        while (m && m != r->msg) { prev = m; m = m->next; }
        if (!m) return; /* taken by MPI_Mprobe */
        if (prev) prev->next = m->next; else unexpected_head = m->next;
        if (unexpected_tail == m) unexpected_tail = prev;
        free(m->data);
        free(m);
        r->msg = NULL;
    } else {
        return;
    }
    r->cancelled = 1;
    r->complete = 1;
    r->error = MPI_SUCCESS;
    if (r->freed) p2p_release(i);
}

static void p2p_status(const struct p2p_req *r, MPI_Status *status) {
    if (r->cancelled) set_status(status, MPI_ANY_SOURCE, MPI_ANY_TAG, 0, 1);
    else if (r->kind == P2P_SEND) set_status(status, 0, r->tag, 0, 0);
    else set_status(status, r->source, r->tag, r->bytes, 0);
    if (status && status != MPI_STATUS_IGNORE) status->MPI_ERROR = r->error;
}

/* --- Requests --- */
/* Every completion function works on these states. A null request, and a persistent
 * request that is not started, are inactive (MPI-5.0 Section 3.7.3). */
enum req_state { REQ_INACTIVE, REQ_PENDING, REQ_DONE };

/* --- Partitioned communication (MPI-5.0 Chapter 4) --- */
/* A partitioned send (coll_type 103) and receive (104) match at initialization, by
 * communicator and tag, in the order of their initialization calls (Section 4.2.1), and
 * stay matched until one of them is freed. MPI_Pready packs its partition of the send
 * buffer into the packed message of the send. A partition of the receive arrives, and is
 * unpacked into the receive buffer, once both requests are started and every send partition
 * that overlaps it in the packed message is ready; the two sides may have different numbers
 * of partitions. A send completes when its receive has taken every partition, and a receive
 * when every partition has arrived. */
static unsigned long part_seq = 0;

static MPI_Count part_bytes(const PersistReq *r) {
    return (r->coll_type == 103 ? r->sendcount : r->recvcount) * r->held[0]->size;
}

static int part_all_marked(const PersistReq *r) {
    for (int i = 0; i < r->partitions; i++) if (!r->marks[i]) return 0;
    return 1;
}

/* The oldest unmatched partitioned request of the given kind that matches comm and tag, or 0. */
static int part_find(int coll_type, MPI_Comm comm, int tag) {
    int best = 0;
    for (int i = 1; i < MAX_PERSIST_REQ; i++) {
        const PersistReq *q = &persist_queue[i];
        if (q->active && q->coll_type == coll_type && !q->partner && q->root != MPI_PROC_NULL
            && q->comm == comm && q->tag == tag && (!best || q->seq < persist_queue[best].seq)) best = i;
    }
    return best;
}

/* Deliver the receive partitions of the matched receive of send s that are ready. */
static void part_progress(PersistReq *s) {
    if (!s->partner || !s->started || s->delivered) return;
    PersistReq *rv = &persist_queue[s->partner];
    /* A receive that has every partition belongs to an earlier start of the send. */
    if (!rv->started || part_all_marked(rv)) return;
    struct dtype *t = rv->held[0];
    MPI_Count sb = part_bytes(s), rb = part_bytes(rv);
    for (int j = 0; j < rv->partitions; j++) {
        if (rv->marks[j]) continue;
        int ready = 1;
        if (rb == 0) ready = part_all_marked(s);
        else for (MPI_Count k = j * rb / sb; k <= ((j + 1) * rb - 1) / sb && ready; k++) ready = s->marks[k];
        if (!ready) continue;
        type_unpack(s->packed + j * rb, rb, BUF_AT(rv->recvbuf, j * rv->recvcount * (t->ub - t->lb)), rv->recvcount, t);
        rv->marks[j] = 1;
    }
    if (part_all_marked(rv)) s->delivered = 1;
}

static int part_init(int is_recv, const void *buf, int partitions, MPI_Count count, MPI_Datatype datatype,
                     int peer, int tag, MPI_Comm comm, MPI_Request *request) {
    if (!request) return MPI_ERR_REQUEST;
    /* Wildcards are not allowed for the source and tag (Section 4.2.1). */
    int err = p2p_check(comm, count, peer, tag, 0);
    if (err != MPI_SUCCESS) return err;
    if (partitions <= 0) return MPI_ERR_ARG;
    struct dtype *t = type_get(datatype);
    if (!t) return MPI_ERR_TYPE;
    MPI_Count bytes = partitions * count * t->size;
    int match = peer == MPI_PROC_NULL ? 0 : part_find(is_recv ? 103 : 104, comm, tag);
    /* The send and receive buffers must have the same size. */
    if (match && persist_queue[match].partitions * part_bytes(&persist_queue[match]) != bytes) return MPI_ERR_TRUNCATE;
    unsigned char *marks = (unsigned char *)calloc((size_t)partitions, 1);
    char *packed = is_recv ? NULL : (char *)malloc(bytes > 0 ? (size_t)bytes : 1);
    if (!marks || (!is_recv && !packed)) { free(marks); free(packed); return MPI_ERR_NO_MEM; }
    P_REQ_ALLOC(id, request);
    if (!r) { free(marks); free(packed); return MPI_ERR_NO_MEM; }
    r->coll_type = is_recv ? 104 : 103;
    if (is_recv) { r->recvbuf = (void *)(uintptr_t)buf; r->recvcount = count; }
    else { r->sendbuf = buf; r->sendcount = count; }
    r->root = peer; r->tag = tag; r->comm = comm;
    r->partitions = partitions; r->seq = ++part_seq; r->marks = marks; r->packed = packed; r->delivered = 0;
    r->partner = match;
    if (match) persist_queue[match].partner = id;
    persist_hold(r, datatype, MPI_DATATYPE_NULL);
    return MPI_SUCCESS;
}

static int part_start(PersistReq *r) {
    r->started = 1;
    memset(r->marks, 0, (size_t)r->partitions);
    if (r->coll_type == 103) { r->delivered = 0; return MPI_SUCCESS; }
    /* Nothing arrives from MPI_PROC_NULL, so every partition is complete. */
    if (r->root == MPI_PROC_NULL) memset(r->marks, 1, (size_t)r->partitions);
    else if (r->partner) part_progress(&persist_queue[r->partner]);
    return MPI_SUCCESS;
}

static enum req_state part_state(const PersistReq *r) {
    if (!r->started) return REQ_INACTIVE;
    if (r->coll_type == 104 || r->root == MPI_PROC_NULL) return part_all_marked(r) ? REQ_DONE : REQ_PENDING;
    return r->delivered ? REQ_DONE : REQ_PENDING;
}

static void part_status(const PersistReq *r, MPI_Status *status) {
    if (r->coll_type == 103) set_status(status, 0, r->tag, 0, 0);
    else if (r->root == MPI_PROC_NULL) set_status(status, MPI_PROC_NULL, MPI_ANY_TAG, 0, 0);
    else set_status(status, 0, r->tag, r->partitions * part_bytes(r), 0);
}

/* Mark n partitions of a partitioned send ready: list[k], or low + k without a list. The
 * call checks every partition before it marks any. */
static int part_ready(MPI_Request request, int n, const int *list, int low) {
    int rid = (int)(intptr_t)request;
    if (rid < PERSIST_ID_OFFSET || rid >= PERSIST_ID_OFFSET + MAX_PERSIST_REQ) return MPI_ERR_REQUEST;
    PersistReq *r = &persist_queue[rid - PERSIST_ID_OFFSET];
    if (!r->active || r->coll_type != 103 || !r->started) return MPI_ERR_REQUEST;
    if (n < 0) return MPI_ERR_ARG;
    /* A partition out of range, or marked twice, is erroneous (Section 4.2.1). Mark the
     * partitions 2 while checking, to find one named twice in the list. */
    int k, err = MPI_SUCCESS;
    for (k = 0; k < n; k++) {
        int i = list ? list[k] : low + k;
        if (i < 0 || i >= r->partitions || r->marks[i]) { err = MPI_ERR_ARG; break; }
        r->marks[i] = 2;
    }
    if (err != MPI_SUCCESS) {
        for (int m = 0; m < k; m++) r->marks[list ? list[m] : low + m] = 0;
        return err;
    }
    MPI_Count sb = part_bytes(r);
    struct dtype *t = r->held[0];
    for (k = 0; k < n; k++) {
        int i = list ? list[k] : low + k;
        type_pack(BUF_AT(r->sendbuf, i * r->sendcount * (t->ub - t->lb)), r->sendcount, t, r->packed + i * sb, sb);
        r->marks[i] = 1;
    }
    part_progress(r);
    return MPI_SUCCESS;
}

static int is_persistent(MPI_Request request) {
    int rid = (int)(intptr_t)request;
    return rid >= PERSIST_ID_OFFSET && rid < PERSIST_ID_OFFSET + MAX_PERSIST_REQ;
}

/* The entry of a persistent request in persist_queue, or NULL. */
static PersistReq *persist_of(MPI_Request request) {
    int rid = (int)(intptr_t)request;
    return rid >= PERSIST_ID_OFFSET && rid < PERSIST_ID_OFFSET + MAX_PERSIST_REQ ? &persist_queue[rid - PERSIST_ID_OFFSET] : NULL;
}

/* The point-to-point request behind a request, or NULL. */
static struct p2p_req *p2p_of(MPI_Request request, int *index) {
    PersistReq *pr = persist_of(request);
    if (pr) return pr->coll_type == 101 || pr->coll_type == 102 ? p2p_lookup(pr->p2p_req, index) : NULL;
    return p2p_lookup(request, index);
}

/* --- Generalized requests (MPI-5.0 Section 13.2) --- */
/* The application performs the operation of a generalized request and reports its end
 * with MPI_Grequest_complete. The request of entry i in generation g has the handle
 * GREQ_OFFSET + g * GREQ_MAX + i. An entry starts a new generation when it is released, so
 * a stale copy of a handle names no request even after the entry is reused. The handles
 * lie above those of every other kind of request and fit in an int. */
#define GREQ_OFFSET (1 << 24)
#define GREQ_MAX (1 << 16)
#define GREQ_GENERATIONS ((INT_MAX - GREQ_OFFSET) / GREQ_MAX)
struct greq {
    int live;
    int generation;
    int complete;   /* MPI_Grequest_complete was called */
    int freed;      /* MPI_Request_free was called before the completion */
    MPI_Grequest_query_function *query_fn;
    MPI_Grequest_free_function *free_fn;
    MPI_Grequest_cancel_function *cancel_fn;
    void *extra_state;
};
static struct greq *greqs = NULL;
static int num_greqs = 0, greqs_cap = 0;

/* The entry of a live generalized request, or -1. A callback may start generalized
 * requests and so move the table: callers use the index and look the entry up again after
 * a callback, never a pointer kept across one. */
static int greq_of(MPI_Request request) {
    intptr_t v = (intptr_t)request - GREQ_OFFSET;
    if (v < 0 || v >= (intptr_t)GREQ_GENERATIONS * GREQ_MAX) return -1;
    int i = (int)(v % GREQ_MAX);
    return i < num_greqs && greqs[i].live && greqs[i].generation == (int)(v / GREQ_MAX) ? i : -1;
}

/* Whether a handle lies in the range of generalized requests but names no live one, like a
 * copy of a request that has been completed or freed. */
static int greq_stale(MPI_Request request) {
    intptr_t v = (intptr_t)request - GREQ_OFFSET;
    return v >= 0 && v < (intptr_t)GREQ_GENERATIONS * GREQ_MAX && greq_of(request) < 0;
}

/* Check the requests given to a completion or status function: a stale generalized request
 * gives MPI_ERR_REQUEST. */
static int requests_check(int n, const MPI_Request *requests) {
    if (n < 0 || (n > 0 && !requests)) return MPI_ERR_ARG;
    for (int i = 0; i < n; i++) if (greq_stale(requests[i])) return MPI_ERR_REQUEST;
    return MPI_SUCCESS;
}

/* Fill status by the query callback. The callback always gets a valid status, which it
 * may leave partly unset, so the status starts empty. */
static int greq_query(int i, MPI_Status *status) {
    MPI_Status scratch;
    if (!status || status == MPI_STATUS_IGNORE) status = &scratch;
    set_empty_status(status);
    MPI_Grequest_query_function *query_fn = greqs[i].query_fn;
    return query_fn ? query_fn(greqs[i].extra_state, status) : MPI_SUCCESS;
}

/* Release the entry, then run the free callback. */
static int greq_release(int i) {
    MPI_Grequest_free_function *free_fn = greqs[i].free_fn;
    void *extra_state = greqs[i].extra_state;
    greqs[i].live = 0;
    greqs[i].generation = (greqs[i].generation + 1) % GREQ_GENERATIONS;
    return free_fn ? free_fn(extra_state) : MPI_SUCCESS;
}

static enum req_state request_state(MPI_Request request) {
    if (request == MPI_REQUEST_NULL) return REQ_INACTIVE;
    int gi = greq_of(request);
    if (gi >= 0) return greqs[gi].complete ? REQ_DONE : REQ_PENDING;
    struct p2p_req *r = p2p_of(request, NULL);
    if (r) return r->complete ? REQ_DONE : REQ_PENDING;
    PersistReq *pr = persist_of(request);
    /* A persistent send or receive without a request is not started. A persistent
     * collective runs at MPI_Start, so it is complete once started (Section 6.13). */
    if (pr && (pr->coll_type == 101 || pr->coll_type == 102)) return REQ_INACTIVE;
    if (pr && (pr->coll_type == 103 || pr->coll_type == 104)) return part_state(pr);
    if (pr) return pr->started ? REQ_DONE : REQ_INACTIVE;
    return REQ_DONE;
}

/* Write the status of a request that is not pending, and return the error of its
 * operation. With finish, also release the request, and set *request to MPI_REQUEST_NULL
 * unless it is persistent; a persistent request becomes inactive. */
static int request_result(MPI_Request *request, MPI_Status *status, int finish) {
    int gi = greq_of(*request);
    if (gi >= 0) {
        /* A completion function runs the query callback, then the free callback, and
         * returns the error of the free callback, or else that of the query callback
         * (Section 13.2). */
        int err = greq_query(gi, status);
        if (!finish) return err;
        int free_err = greq_release(gi);
        *request = MPI_REQUEST_NULL;
        return free_err != MPI_SUCCESS ? free_err : err;
    }
    int i;
    struct p2p_req *r = p2p_of(*request, &i);
    int err = MPI_SUCCESS;
    if (r) {
        p2p_status(r, status);
        err = r->error;
        if (finish) p2p_release(i);
    } else {
        PersistReq *pr = persist_of(*request);
        if (pr && (pr->coll_type == 103 || pr->coll_type == 104)) part_status(pr, status);
        else set_empty_status(status);
    }
    if (!finish) return err;
    if (is_persistent(*request)) {
        PersistReq *pr = persist_of(*request);
        if (pr && r) pr->p2p_req = MPI_REQUEST_NULL;
        if (pr) pr->started = 0;
    } else {
        *request = MPI_REQUEST_NULL;
    }
    return err;
}

static MPI_Status *status_at(MPI_Status *statuses, int i) {
    return (statuses && statuses != MPI_STATUSES_IGNORE) ? &statuses[i] : MPI_STATUS_IGNORE;
}

/* The end of a multiple completion or status call with the errors errs of its n statuses
 * (MPI-5.0 Section 3.7.5). With an error, the call sets the error field of every status and
 * returns MPI_ERR_IN_STATUS. Otherwise the statuses keep the error fields that their
 * completions wrote, such as one a query callback set. */
static int multiple_result(int n, const int *errs, MPI_Status *statuses) {
    int failed = 0;
    for (int i = 0; i < n; i++) if (errs[i] != MPI_SUCCESS) failed = 1;
    if (!failed) return MPI_SUCCESS;
    for (int i = 0; i < n; i++) {
        MPI_Status *st = status_at(statuses, i);
        if (st != MPI_STATUS_IGNORE) st->MPI_ERROR = errs[i];
    }
    return MPI_ERR_IN_STATUS;
}

/* The error that a wait returns for a request that only a later call could complete. */
#define ERR_DEADLOCK MPI_ERR_OTHER

/* --- Files (MPI-5.0 Chapter 14) --- */
/* A file opened by MPI_File_open. Its view (Section 14.3) starts disp bytes into the file
 * and tiles the rest with copies of filetype, extent(filetype) bytes apart. An access sees
 * the bytes that the type map of each copy covers, in type-map order: runs lists them for
 * one copy, as offsets from the start of the copy. The file pointers count bytes of this
 * visible data; MPI_File_get_position reports them in etypes. */
struct file_run { MPI_Aint off; MPI_Count len; };
enum split_kind { SPLIT_NONE, SPLIT_READ_ALL, SPLIT_READ_AT_ALL, SPLIT_READ_ORDERED,
                  SPLIT_WRITE_ALL, SPLIT_WRITE_AT_ALL, SPLIT_WRITE_ORDERED };
struct mpi_file {
    int fd, amode, atomicity;
    char *filename;                   /* for MPI_MODE_DELETE_ON_CLOSE */
    MPI_Offset disp;
    struct dtype *etype, *filetype;   /* the view holds a reference to both */
    char datarep[MPI_MAX_DATAREP_STRING];
    struct file_run *runs;
    int nruns, contiguous;            /* contiguous: the copies of filetype abut */
    MPI_Offset pos, shared_pos;       /* the file pointers, in bytes of visible data */
    enum split_kind split;            /* the split collective begun and not yet ended */
    const void *split_buf;
    MPI_Count split_bytes;
};
static struct mpi_file **files = NULL;
static int num_files = 0, files_cap = 0;
#define FILE_HANDLE_OFFSET 10000
static struct mpi_file *file_get(MPI_File fh) {
    intptr_t i = (intptr_t)fh - FILE_HANDLE_OFFSET;
    return i >= 0 && i < num_files ? files[i] : NULL;
}
#define CHECK_FILE(fh) do { if (!file_get(fh)) return MPI_ERR_FILE; } while (0)
/* The error handler functions also take MPI_FILE_NULL, whose handler new files get. */
#define CHECK_FILE_OR_NULL(fh) do { if ((fh) != MPI_FILE_NULL && !file_get(fh)) return MPI_ERR_FILE; } while (0)

/* The error class of a failed system call on a file (Section 14.7). */
static int file_errno(int e) {
    switch (e) {
    case ENOENT: return MPI_ERR_NO_SUCH_FILE;
    case EEXIST: return MPI_ERR_FILE_EXISTS;
    case EACCES: case EPERM: return MPI_ERR_ACCESS;
    case EROFS: return MPI_ERR_READ_ONLY;
    case ENOSPC: return MPI_ERR_NO_SPACE;
#ifdef EDQUOT
    case EDQUOT: return MPI_ERR_QUOTA;
#endif
    case ENAMETOOLONG: case ENOTDIR: case EISDIR: return MPI_ERR_BAD_FILE;
    default: return MPI_ERR_IO;
    }
}

/* Data representations registered with MPI_Register_datarep. One without conversion
 * functions accesses the data in the native representation (Section 14.5.3). */
struct datarep { char name[MPI_MAX_DATAREP_STRING]; int converts; };
static struct datarep *datareps = NULL;
static int num_datareps = 0, datareps_cap = 0;

static int datarep_register(const char *name, int converts) {
    if (!name || strlen(name) >= MPI_MAX_DATAREP_STRING) return MPI_ERR_ARG;
    if (strcmp(name, "native") == 0 || strcmp(name, "internal") == 0 || strcmp(name, "external32") == 0) return MPI_ERR_DUP_DATAREP;
    for (int i = 0; i < num_datareps; i++) if (strcmp(datareps[i].name, name) == 0) return MPI_ERR_DUP_DATAREP;
    if (grow_array((void **)&datareps, &datareps_cap, num_datareps + 1, sizeof(*datareps)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
    strcpy(datareps[num_datareps].name, name);
    datareps[num_datareps++].converts = converts;
    return MPI_SUCCESS;
}

/* The stub stores data in the native representation only: "native" and "internal" (which
 * the stub chooses to be native), and registered representations without conversion
 * functions. */
static int datarep_check(const char *name) {
    if (!name) return MPI_ERR_ARG;
    if (strcmp(name, "native") == 0 || strcmp(name, "internal") == 0) return MPI_SUCCESS;
    for (int i = 0; i < num_datareps; i++)
        if (strcmp(datareps[i].name, name) == 0) return datareps[i].converts ? MPI_ERR_UNSUPPORTED_DATAREP : MPI_SUCCESS;
    return MPI_ERR_UNSUPPORTED_DATAREP;
}

/* Collect the runs of bytes of one copy of a filetype, merging runs that touch. */
struct run_walk { struct walk w; struct file_run *runs; int n, cap; };
static int collect_run(struct walk *w, char *addr, MPI_Count bytes, struct dtype *basic) {
    (void)basic;
    struct run_walk *rw = (struct run_walk *)w;
    MPI_Aint off = (MPI_Aint)(intptr_t)addr;
    if (rw->n > 0 && rw->runs[rw->n - 1].off + rw->runs[rw->n - 1].len == off) { rw->runs[rw->n - 1].len += bytes; return 0; }
    if (grow_array((void **)&rw->runs, &rw->cap, rw->n + 1, sizeof(*rw->runs)) != MPI_SUCCESS) { w->err = MPI_ERR_NO_MEM; return 1; }
    rw->runs[rw->n++] = (struct file_run){ off, bytes };
    return 0;
}

/* The runs of filetype t for a view with etype e. The filetype must consist of whole
 * etypes, and its displacements must be nonnegative and nondecreasing (Section 14.3). */
static int view_runs(struct dtype *e, struct dtype *t, struct file_run **runs, int *nruns) {
    if (e->size == 0 || t->size == 0 || t->size % e->size != 0 || t->ub - t->lb <= 0) return MPI_ERR_TYPE;
    struct run_walk rw;
    memset(&rw, 0, sizeof(rw));
    rw.w.fn = collect_run;
    walk_copies(&rw.w, t, 0, 1);
    if (rw.w.err != MPI_SUCCESS) { free(rw.runs); return rw.w.err; }
    for (int i = 0; i < rw.n; i++)
        if (rw.runs[i].off < 0 || (i > 0 && rw.runs[i].off < rw.runs[i - 1].off + rw.runs[i - 1].len)) { free(rw.runs); return MPI_ERR_TYPE; }
    *runs = rw.runs;
    *nruns = rw.n;
    return MPI_SUCCESS;
}

/* The position in the view of byte v of the visible data: the copy of the filetype, the
 * run in it, and the offset in the run. */
struct view_pos { MPI_Offset copy; int run; MPI_Count in; };
static struct view_pos view_locate(const struct mpi_file *f, MPI_Offset v) {
    struct view_pos p = { 0, 0, 0 };
    if (f->contiguous) { p.in = v; return p; }
    p.copy = v / f->filetype->size;
    MPI_Count r = v % f->filetype->size;
    while (r >= f->runs[p.run].len) r -= f->runs[p.run++].len;
    p.in = r;
    return p;
}
static MPI_Offset view_offset(const struct mpi_file *f, struct view_pos p) {
    return f->disp + p.copy * (f->filetype->ub - f->filetype->lb) + f->runs[p.run].off + p.in;
}

/* Read or write bytes of visible data at visible byte v. A read stops at the end of the
 * file; *done gets the bytes transferred. */
static int view_access(struct mpi_file *f, int writing, MPI_Offset v, char *data, MPI_Count bytes, MPI_Count *done) {
    struct view_pos p = view_locate(f, v);
    *done = 0;
    while (*done < bytes) {
        MPI_Count n = bytes - *done;
        if (!f->contiguous && n > f->runs[p.run].len - p.in) n = f->runs[p.run].len - p.in;
        MPI_Offset at = view_offset(f, p);
        ssize_t k = writing ? pwrite(f->fd, data + *done, (size_t)n, (off_t)at) : pread(f->fd, data + *done, (size_t)n, (off_t)at);
        if (k < 0) return file_errno(errno);
        if (k == 0) return writing ? MPI_ERR_IO : MPI_SUCCESS;
        *done += k;
        p.in += k;
        if (!f->contiguous && p.in == f->runs[p.run].len) {
            p.in = 0;
            if (++p.run == f->nruns) { p.run = 0; p.copy++; }
        }
    }
    return MPI_SUCCESS;
}

/* The bytes of visible data before the end of the file. */
static int view_eof(const struct mpi_file *f, MPI_Offset *visible) {
    struct stat st;
    if (fstat(f->fd, &st) != 0) return file_errno(errno);
    MPI_Offset rest = (MPI_Offset)st.st_size - f->disp;
    *visible = 0;
    if (rest <= 0) return MPI_SUCCESS;
    if (f->contiguous) { *visible = rest > f->runs[0].off ? rest - f->runs[0].off : 0; return MPI_SUCCESS; }
    MPI_Aint ext = f->filetype->ub - f->filetype->lb;
    MPI_Offset copies = rest / ext, tail = rest % ext;
    *visible = copies * f->filetype->size;
    for (int i = 0; i < f->nruns; i++)
        if (tail > f->runs[i].off) *visible += tail - f->runs[i].off < f->runs[i].len ? tail - f->runs[i].off : f->runs[i].len;
    return MPI_SUCCESS;
}

/* Set the view of f; the file pointers go back to the start of the view. */
static int view_set(struct mpi_file *f, MPI_Offset disp, struct dtype *e, struct dtype *t, const char *datarep) {
    struct file_run *runs = NULL;
    int nruns = 0;
    int err = view_runs(e, t, &runs, &nruns);
    if (err != MPI_SUCCESS) return err;
    type_ref(e);
    type_ref(t);
    type_release(f->etype);
    type_release(f->filetype);
    free(f->runs);
    f->etype = e;
    f->filetype = t;
    f->runs = runs;
    f->nruns = nruns;
    /* With one run that fills the extent, the copies abut and the view is contiguous. */
    f->contiguous = nruns == 1 && runs[0].len == t->ub - t->lb;
    f->disp = disp;
    snprintf(f->datarep, sizeof(f->datarep), "%s", datarep);
    f->pos = f->shared_pos = 0;
    return MPI_SUCCESS;
}

enum file_ptr { PTR_EXPLICIT, PTR_INDIVIDUAL, PTR_SHARED };

/* Read or write count copies of datatype at buf: at offset etypes into the view, or at the
 * individual or the shared file pointer, which then moves past the data accessed
 * (Section 14.4). *done gets the bytes transferred. */
static int file_io(MPI_File fh, int writing, enum file_ptr ptr, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Count *done) {
    *done = 0;
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (writing && (f->amode & MPI_MODE_RDONLY)) return MPI_ERR_READ_ONLY;
    if (!writing && (f->amode & MPI_MODE_WRONLY)) return MPI_ERR_ACCESS;
    /* A file opened with MPI_MODE_SEQUENTIAL has only the shared file pointer. */
    if (ptr != PTR_SHARED && (f->amode & MPI_MODE_SEQUENTIAL)) return MPI_ERR_UNSUPPORTED_OPERATION;
    struct dtype *t = type_get(datatype);
    if (!t) return MPI_ERR_TYPE;
    if (count < 0) return MPI_ERR_COUNT;
    if (ptr == PTR_EXPLICIT && offset < 0) return MPI_ERR_ARG;
    MPI_Offset *fp = ptr == PTR_INDIVIDUAL ? &f->pos : ptr == PTR_SHARED ? &f->shared_pos : NULL;
    MPI_Offset v = fp ? *fp : offset * f->etype->size;
    MPI_Count bytes = count * t->size;
    if (bytes == 0) return MPI_SUCCESS;
    int direct = type_is_run(t, count);
    char *data = direct ? (char *)BUF_AT(buf, t->true_lb) : (char *)malloc((size_t)bytes);
    if (!data) return MPI_ERR_NO_MEM;
    if (writing && !direct) type_pack(buf, count, t, data, bytes);
    int err = view_access(f, writing, v, data, bytes, done);
    if (!writing && !direct && *done > 0) type_unpack(data, *done, buf, count, t);
    if (!direct) free(data);
    if (fp) *fp += *done;
    return err;
}

/* The status of a file access: the bytes transferred. */
static void file_status(MPI_Status *status, MPI_Count bytes) { set_status(status, MPI_ANY_SOURCE, MPI_ANY_TAG, bytes, 0); }

/* A nonblocking access runs at once; its request is a complete generalized request whose
 * status holds the bytes transferred. */
static int file_request_query(void *extra, MPI_Status *status) { file_status(status, *(MPI_Count *)extra); return MPI_SUCCESS; }
static int file_request_free(void *extra) { free(extra); return MPI_SUCCESS; }
static int file_request(int err, MPI_Count bytes, MPI_Request *request) {
    if (err != MPI_SUCCESS) return err;
    MPI_Count *extra = (MPI_Count *)malloc(sizeof(*extra));
    if (!extra) return MPI_ERR_NO_MEM;
    *extra = bytes;
    err = MPI_Grequest_start(file_request_query, file_request_free, NULL, extra, request);
    if (err != MPI_SUCCESS) { free(extra); return err; }
    return MPI_Grequest_complete(*request);
}

/* A split collective access runs in its begin call; the end call returns its status. Only
 * one split collective can be active on a file at a time (Section 14.4.5). */
static int file_split_begin(MPI_File fh, enum split_kind kind, enum file_ptr ptr, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (f->split != SPLIT_NONE) return MPI_ERR_OTHER;
    MPI_Count done = 0;
    int err = file_io(fh, kind >= SPLIT_WRITE_ALL, ptr, offset, (void *)(uintptr_t)buf, count, datatype, &done);
    if (err != MPI_SUCCESS) return err;
    f->split = kind;
    f->split_buf = buf;
    f->split_bytes = done;
    return MPI_SUCCESS;
}
/* The end call must match the begin call in kind and buffer. */
static int file_split_end(MPI_File fh, enum split_kind kind, const void *buf, MPI_Status *status) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (f->split != kind || f->split_buf != buf) return MPI_ERR_OTHER;
    f->split = SPLIT_NONE;
    file_status(status, f->split_bytes);
    return MPI_SUCCESS;
}

/* Move a file pointer to offset etypes from the start of the view, the current position,
 * or the end of the file (Section 14.4.3). */
static int file_seek(MPI_File fh, MPI_Offset offset, int whence, int shared) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (!shared && (f->amode & MPI_MODE_SEQUENTIAL)) return MPI_ERR_UNSUPPORTED_OPERATION;
    MPI_Offset *fp = shared ? &f->shared_pos : &f->pos;
    MPI_Count esize = f->etype->size;
    MPI_Offset base;
    switch (whence) {
    case MPI_SEEK_SET: base = 0; break;
    case MPI_SEEK_CUR: base = *fp / esize; break;
    case MPI_SEEK_END: {
        MPI_Offset visible;
        int err = view_eof(f, &visible);
        if (err != MPI_SUCCESS) return err;
        base = (visible + esize - 1) / esize;
        break;
    }
    default: return MPI_ERR_ARG;
    }
    if (base + offset < 0) return MPI_ERR_ARG;
    *fp = (base + offset) * esize;
    return MPI_SUCCESS;
}

/* The handle of a datatype of a view for MPI_File_get_view: a predefined datatype itself,
 * a derived one as a new handle that the caller frees. */
static int view_type_handle(struct dtype *t, MPI_Datatype *handle) {
    if (t->predefined) { *handle = t->handle; return MPI_SUCCESS; }
    return MPI_Type_dup(t->handle, handle);
}

/* --- Reduction operations --- */
/* The operations a user makes with MPI_Op_create: entry i has the handle OP_OFFSET + i. A
 * freed entry is reused. */
#define OP_OFFSET HANDLE_OFFSET
struct user_op { int live, commute; MPI_User_function *fn; MPI_User_function_c *fn_c; };
static struct user_op *user_ops = NULL;
static int num_user_ops = 0, user_ops_cap = 0;
static struct user_op *user_op_get(MPI_Op op) {
    intptr_t i = (intptr_t)op - OP_OFFSET;
    return i >= 0 && i < num_user_ops && user_ops[i].live ? &user_ops[i] : NULL;
}
static int op_is_predefined(MPI_Op op) {
    return op == MPI_SUM || op == MPI_MIN || op == MPI_MAX || op == MPI_PROD || op == MPI_BAND || op == MPI_BOR
        || op == MPI_BXOR || op == MPI_LAND || op == MPI_LOR || op == MPI_LXOR || op == MPI_MINLOC
        || op == MPI_MAXLOC || op == MPI_REPLACE || op == MPI_NO_OP;
}

/* The kinds of basic element a predefined operation computes with. The stub has no
 * arithmetic for 2-byte and 16-byte reals, 16-byte integers, or the 4-byte and 32-byte
 * Fortran complex types. */
enum num_kind { NUM_NONE, NUM_BYTE, NUM_SINT, NUM_UINT, NUM_FLOAT, NUM_DOUBLE, NUM_LDOUBLE, NUM_CFLOAT, NUM_CDOUBLE, NUM_CLDOUBLE };
static enum num_kind num_kind(const struct dtype *b) {
    switch (b->ext) {
    case EXT_BYTES: return NUM_BYTE;
    case EXT_SIGNED: return b->size <= 8 ? NUM_SINT : NUM_NONE;
    case EXT_UNSIGNED: return b->size <= 8 ? NUM_UINT : NUM_NONE;
    case EXT_FLOAT:
        if (b->parts == 1) return b->size == sizeof(float) ? NUM_FLOAT : b->size == sizeof(double) ? NUM_DOUBLE : NUM_NONE;
        return b->size == 2 * sizeof(float) ? NUM_CFLOAT : b->size == 2 * sizeof(double) ? NUM_CDOUBLE : NUM_NONE;
    case EXT_LONG_DOUBLE: return b->parts == 1 ? NUM_LDOUBLE : NUM_CLDOUBLE;
    }
    return NUM_NONE;
}

/* Whether op applies to elements of this kind (Section 6.9.2). C integers include the
 * Fortran LOGICAL types and C bool here, which the stub stores as unsigned integers. */
static int op_applies(MPI_Op op, enum num_kind k) {
    int integer = k == NUM_SINT || k == NUM_UINT, real = k == NUM_FLOAT || k == NUM_DOUBLE || k == NUM_LDOUBLE;
    int complex = k == NUM_CFLOAT || k == NUM_CDOUBLE || k == NUM_CLDOUBLE;
    if (op == MPI_SUM || op == MPI_PROD) return integer || real || complex;
    if (op == MPI_MAX || op == MPI_MIN) return integer || real;
    if (op == MPI_LAND || op == MPI_LOR || op == MPI_LXOR) return integer;
    if (op == MPI_BAND || op == MPI_BOR || op == MPI_BXOR) return integer || k == NUM_BYTE;
    return 0;
}

static int64_t get_sint(const char *p, size_t n) {
    switch (n) {
    case 1: { int8_t v; memcpy(&v, p, 1); return v; }
    case 2: { int16_t v; memcpy(&v, p, 2); return v; }
    case 4: { int32_t v; memcpy(&v, p, 4); return v; }
    default: { int64_t v; memcpy(&v, p, 8); return v; }
    }
}
static uint64_t get_uint(const char *p, size_t n) {
    switch (n) {
    case 1: { uint8_t v; memcpy(&v, p, 1); return v; }
    case 2: { uint16_t v; memcpy(&v, p, 2); return v; }
    case 4: { uint32_t v; memcpy(&v, p, 4); return v; }
    default: { uint64_t v; memcpy(&v, p, 8); return v; }
    }
}
/* Store the low n bytes of v, which two's complement makes right for signed values too. */
static void put_uint(char *p, size_t n, uint64_t v) {
    switch (n) {
    case 1: { uint8_t x = (uint8_t)v; memcpy(p, &x, 1); break; }
    case 2: { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); break; }
    case 4: { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); break; }
    default: memcpy(p, &v, 8);
    }
}

/* io = in op io for one integer element of n bytes. Sums and products wrap, computed in
 * unsigned arithmetic because signed overflow is undefined in C. */
static void op_integer(MPI_Op op, int is_signed, size_t n, const char *in, char *io) {
    uint64_t a = is_signed ? (uint64_t)get_sint(in, n) : get_uint(in, n);
    uint64_t b = is_signed ? (uint64_t)get_sint(io, n) : get_uint(io, n);
    int less = is_signed ? (int64_t)a < (int64_t)b : a < b;
    uint64_t r;
    if (op == MPI_SUM) r = a + b;
    else if (op == MPI_PROD) r = a * b;
    else if (op == MPI_MAX) r = less ? b : a;
    else if (op == MPI_MIN) r = less ? a : b;
    else if (op == MPI_LAND) r = a && b;
    else if (op == MPI_LOR) r = a || b;
    else if (op == MPI_LXOR) r = !a != !b;
    else if (op == MPI_BAND) r = a & b;
    else if (op == MPI_BOR) r = a | b;
    else r = a ^ b;
    put_uint(io, n, r);
}

#define OP_REAL(T) do { \
    T a, b; memcpy(&a, in, sizeof(T)); memcpy(&b, io, sizeof(T)); \
    T r = op == MPI_SUM ? a + b : op == MPI_PROD ? a * b : op == MPI_MAX ? (a > b ? a : b) : (a < b ? a : b); \
    memcpy(io, &r, sizeof(T)); \
} while (0)
#define OP_COMPLEX(T) do { \
    T a[2], b[2], r[2]; memcpy(a, in, sizeof(a)); memcpy(b, io, sizeof(b)); \
    if (op == MPI_SUM) { r[0] = a[0] + b[0]; r[1] = a[1] + b[1]; } \
    else { r[0] = a[0] * b[0] - a[1] * b[1]; r[1] = a[0] * b[1] + a[1] * b[0]; } \
    memcpy(io, r, sizeof(r)); \
} while (0)

/* io = in op io for one element; op_applies(op, num_kind(b)) holds. */
static void op_element(MPI_Op op, const struct dtype *b, const char *in, char *io) {
    switch (num_kind(b)) {
    case NUM_BYTE: { unsigned char a = (unsigned char)*in, c = (unsigned char)*io;
                     *io = (char)(op == MPI_BAND ? a & c : op == MPI_BOR ? a | c : a ^ c); break; }
    case NUM_SINT: op_integer(op, 1, (size_t)b->size, in, io); break;
    case NUM_UINT: op_integer(op, 0, (size_t)b->size, in, io); break;
    case NUM_FLOAT: OP_REAL(float); break;
    case NUM_DOUBLE: OP_REAL(double); break;
    case NUM_LDOUBLE: OP_REAL(long double); break;
    case NUM_CFLOAT: OP_COMPLEX(float); break;
    case NUM_CDOUBLE: OP_COMPLEX(double); break;
    case NUM_CLDOUBLE: OP_COMPLEX(long double); break;
    case NUM_NONE: break;
    }
}

/* Compare two values of one kind for MINLOC and MAXLOC: negative, zero or positive. */
static int compare_values(const struct dtype *b, const char *x, const char *y) {
    switch (num_kind(b)) {
    case NUM_SINT: { int64_t a = get_sint(x, (size_t)b->size), c = get_sint(y, (size_t)b->size); return (a > c) - (a < c); }
    case NUM_UINT: { uint64_t a = get_uint(x, (size_t)b->size), c = get_uint(y, (size_t)b->size); return (a > c) - (a < c); }
    case NUM_FLOAT: { float a, c; memcpy(&a, x, sizeof a); memcpy(&c, y, sizeof c); return (a > c) - (a < c); }
    case NUM_DOUBLE: { double a, c; memcpy(&a, x, sizeof a); memcpy(&c, y, sizeof c); return (a > c) - (a < c); }
    case NUM_LDOUBLE: { long double a, c; memcpy(&a, x, sizeof a); memcpy(&c, y, sizeof c); return (a > c) - (a < c); }
    default: return 0;
    }
}
static int is_real_or_integer(enum num_kind k) { return k == NUM_SINT || k == NUM_UINT || k == NUM_FLOAT || k == NUM_DOUBLE || k == NUM_LDOUBLE; }

/* The type signature of a buffer: its basic elements in type-map order, as maximal runs
 * of elements of one basic type. */
struct run { struct dtype *basic; MPI_Count bytes; };
struct signature { struct walk w; struct run *runs; int n, cap; };
static int record_run(struct walk *w, char *addr, MPI_Count bytes, struct dtype *basic) {
    (void)addr;
    struct signature *sg = (struct signature *)w;
    if (sg->n > 0 && sg->runs[sg->n - 1].basic == basic) { sg->runs[sg->n - 1].bytes += bytes; return 0; }
    if (grow_array((void **)&sg->runs, &sg->cap, sg->n + 1, sizeof(*sg->runs)) != MPI_SUCCESS) { w->err = MPI_ERR_NO_MEM; return 1; }
    sg->runs[sg->n++] = (struct run){ basic, bytes };
    return 0;
}
static int signature_of(struct dtype *t, MPI_Count count, struct signature *sg) {
    memset(sg, 0, sizeof(*sg));
    sg->w.fn = record_run;
    sg->w.by_element = 1;
    walk_copies(&sg->w, t, 0, count);
    if (sg->w.err != MPI_SUCCESS) free(sg->runs);
    return sg->w.err;
}
static int signatures_equal(const struct signature *a, const struct signature *b) {
    if (a->n != b->n) return 0;
    for (int i = 0; i < a->n; i++)
        if (a->runs[i].basic != b->runs[i].basic || a->runs[i].bytes != b->runs[i].bytes) return 0;
    return 1;
}

/* Whether the predefined op applies to data with the signature sg. MINLOC and MAXLOC take
 * the elements in (value, index) pairs. */
static int op_check(MPI_Op op, const struct signature *sg) {
    if (op == MPI_REPLACE || op == MPI_NO_OP) return MPI_SUCCESS;
    int pairs = op == MPI_MINLOC || op == MPI_MAXLOC;
    MPI_Count nelems = 0;
    for (int i = 0; i < sg->n; i++) {
        enum num_kind k = num_kind(sg->runs[i].basic);
        if (k == NUM_NONE) return MPI_ERR_TYPE;
        if (!pairs && !op_applies(op, k)) return MPI_ERR_OP;
        if (pairs && !is_real_or_integer(k)) return MPI_ERR_OP;
        nelems += sg->runs[i].bytes / sg->runs[i].basic->size;
    }
    return pairs && nelems % 2 ? MPI_ERR_OP : MPI_SUCCESS;
}
/* io = in op io, elementwise, for packed data with the signature sg; op_check holds. */
static void op_packed(MPI_Op op, const struct signature *sg, const char *in, char *io) {
    int pairs = op == MPI_MINLOC || op == MPI_MAXLOC;
    MPI_Count pos = 0;
    const struct dtype *value = NULL;
    MPI_Count value_pos = 0;
    for (int i = 0; i < sg->n; i++) {
        const struct dtype *b = sg->runs[i].basic;
        for (MPI_Count k = 0; k < sg->runs[i].bytes / b->size; k++, pos += b->size) {
            if (!pairs) { op_element(op, b, in + pos, io + pos); continue; }
            if (!value) { value = b; value_pos = pos; continue; }
            /* The pair is the value at value_pos and the index at pos. */
            int c = compare_values(value, in + value_pos, io + value_pos);
            if (op == MPI_MAXLOC) c = -c;
            if (c < 0) {
                memcpy(io + value_pos, in + value_pos, (size_t)value->size);
                memcpy(io + pos, in + pos, (size_t)b->size);
            } else if (c == 0 && compare_values(b, in + pos, io + pos) < 0) {
                memcpy(io + pos, in + pos, (size_t)b->size);
            }
            value = NULL;
        }
    }
}

/* tcount copies of ttype at target = origin op target, and the old target data into the
 * result buffer if there is one, as MPI_Get_accumulate does (Section 12.3.4). The
 * signatures of origin and target must match, and so must the size of the result. */
static int accumulate_local(const void *origin, MPI_Count ocount, MPI_Datatype otype,
                            void *result, MPI_Count rcount, MPI_Datatype rtype,
                            void *target, MPI_Count tcount, MPI_Datatype ttype, MPI_Op op) {
    struct dtype *t = type_get(ttype), *o = NULL, *r = NULL;
    if (!t) return MPI_ERR_TYPE;
    if (ocount < 0 || tcount < 0 || rcount < 0) return MPI_ERR_COUNT;
    if (!op_is_predefined(op)) return MPI_ERR_OP;
    MPI_Count bytes = tcount * t->size;
    if (op != MPI_NO_OP) {
        if (!(o = type_get(otype))) return MPI_ERR_TYPE;
        if (ocount * o->size != bytes) return MPI_ERR_COUNT;
    }
    if (result) {
        if (!(r = type_get(rtype))) return MPI_ERR_TYPE;
        if (rcount * r->size != bytes) return MPI_ERR_COUNT;
    }
    if (bytes == 0) return MPI_SUCCESS;
    struct signature ts, os;
    int err = signature_of(t, tcount, &ts);
    if (err != MPI_SUCCESS) return err;
    if (o && (err = signature_of(o, ocount, &os)) == MPI_SUCCESS) {
        if (!signatures_equal(&os, &ts)) err = MPI_ERR_TYPE;
        free(os.runs);
    }
    char *in = NULL, *io = NULL;
    if (err == MPI_SUCCESS && (!(in = (char *)malloc((size_t)bytes)) || !(io = (char *)malloc((size_t)bytes)))) err = MPI_ERR_NO_MEM;
    if (err == MPI_SUCCESS) {
        type_pack(target, tcount, t, io, bytes);
        if (o) type_pack(origin, ocount, o, in, bytes);
        /* Check the operation before anything is written. */
        err = op_check(op, &ts);
    }
    if (err == MPI_SUCCESS) {
        if (r) type_unpack(io, bytes, result, rcount, r);
        if (op == MPI_REPLACE) type_unpack(in, bytes, target, tcount, t);
        else if (op != MPI_NO_OP) { op_packed(op, &ts, in, io); type_unpack(io, bytes, target, tcount, t); }
    }
    free(in); free(io); free(ts.runs);
    return err;
}

/* --- One-sided communication --- */
/* Every operation acts on the window memory before it returns, so the synchronization
 * calls (fence, post-start-complete-wait, lock and flush) only check the window, and the
 * request of an MPI_R* operation is complete at once. */
/* The address of tcount copies of ttype at target_disp in the window, after checking that
 * they lie in the window (Section 12.3): in [base, base + size), or for a dynamic window
 * in one attached region. *addr is NULL for MPI_PROC_NULL, whose operations do nothing. */
static int rma_target(MPI_Win win, int target_rank, MPI_Aint target_disp, MPI_Count tcount, MPI_Datatype ttype, void **addr) {
    struct win *w = win_get(win);
    if (!w) return MPI_ERR_WIN;
    *addr = NULL;
    if (target_rank == MPI_PROC_NULL) return MPI_SUCCESS;
    if (target_rank != 0) return MPI_ERR_RANK;
    struct dtype *t = type_get(ttype);
    if (!t) return MPI_ERR_TYPE;
    if (tcount < 0) return MPI_ERR_COUNT;
    intptr_t a = w->flavor == MPI_WIN_FLAVOR_DYNAMIC ? (intptr_t)target_disp
                                                     : (intptr_t)w->base + target_disp * w->disp_unit;
    if (tcount > 0 && t->size > 0) {
        MPI_Aint ext = t->ub - t->lb;
        intptr_t first = a + t->true_lb + (ext < 0 ? (MPI_Aint)(tcount - 1) * ext : 0);
        intptr_t last = a + t->true_ub + (ext > 0 ? (MPI_Aint)(tcount - 1) * ext : 0);
        int inside = 0;
        if (w->flavor != MPI_WIN_FLAVOR_DYNAMIC)
            inside = first >= (intptr_t)w->base && last <= (intptr_t)w->base + w->size;
        for (int i = 0; i < w->nregions && !inside; i++)
            inside = first >= (intptr_t)w->regions[i].base && last <= (intptr_t)w->regions[i].base + w->regions[i].size;
        if (!inside) return MPI_ERR_RMA_RANGE;
    }
    *addr = (void *)a;
    return MPI_SUCCESS;
}
static int rma_put(const void *origin, MPI_Count ocount, MPI_Datatype otype, int rank, MPI_Aint disp, MPI_Count tcount, MPI_Datatype ttype, MPI_Win win) {
    void *target;
    int err = rma_target(win, rank, disp, tcount, ttype, &target);
    if (err != MPI_SUCCESS || !target) return err;
    struct dtype *o = type_get(otype), *t = type_get(ttype);
    if (!o) return MPI_ERR_TYPE;
    if (ocount < 0) return MPI_ERR_COUNT;
    /* The origin and target data must have the same size (Section 12.3.1). */
    if (ocount * o->size != tcount * t->size) return MPI_ERR_COUNT;
    return typed_copy(origin, ocount, otype, target, tcount, ttype);
}
static int rma_get(void *origin, MPI_Count ocount, MPI_Datatype otype, int rank, MPI_Aint disp, MPI_Count tcount, MPI_Datatype ttype, MPI_Win win) {
    void *target;
    int err = rma_target(win, rank, disp, tcount, ttype, &target);
    if (err != MPI_SUCCESS || !target) return err;
    struct dtype *o = type_get(otype), *t = type_get(ttype);
    if (!o) return MPI_ERR_TYPE;
    if (ocount < 0) return MPI_ERR_COUNT;
    if (ocount * o->size != tcount * t->size) return MPI_ERR_COUNT;
    return typed_copy(target, tcount, ttype, origin, ocount, otype);
}
/* MPI_Accumulate has no result buffer; MPI_Get_accumulate has one. */
static int rma_accumulate(const void *origin, MPI_Count ocount, MPI_Datatype otype, void *result, MPI_Count rcount, MPI_Datatype rtype,
                          int rank, MPI_Aint disp, MPI_Count tcount, MPI_Datatype ttype, MPI_Op op, MPI_Win win) {
    void *target;
    int err = rma_target(win, rank, disp, tcount, ttype, &target);
    if (err != MPI_SUCCESS || !target) return err;
    return accumulate_local(origin, ocount, otype, result, rcount, rtype, target, tcount, ttype, op);
}
/* The request of an RMA operation that the stub completes at once. */
static int rma_request(int err, MPI_Request *request) {
    if (!request) return MPI_ERR_ARG;
    if (err == MPI_SUCCESS) *request = (MPI_Request)(intptr_t)DUMMY_REQUEST_ID;
    return err;
}

/* --- Buffers for buffered mode (MPI-5.0 Section 3.6) --- */
/* Up to one buffer, or MPI_BUFFER_AUTOMATIC, can be attached to the process, to each
 * communicator and to each session. The stub copies every message into its queue when it
 * is sent, so a message never stays in an attached buffer: the flush functions return at
 * once, and the buffered sends do not use the buffer. */
enum buffer_scope { BUFFER_PROCESS, BUFFER_COMM, BUFFER_SESSION };
struct attached_buffer { enum buffer_scope scope; intptr_t owner; void *addr; MPI_Count size; };
static struct attached_buffer *attached = NULL;
static int num_attached = 0, attached_cap = 0;

static int buffer_find(enum buffer_scope scope, intptr_t owner) {
    for (int i = 0; i < num_attached; i++)
        if (attached[i].scope == scope && attached[i].owner == owner) return i;
    return -1;
}

static int buffer_attach(enum buffer_scope scope, intptr_t owner, void *buffer, MPI_Count size) {
    /* The size of MPI_BUFFER_AUTOMATIC is irrelevant. */
    if (buffer != MPI_BUFFER_AUTOMATIC && size < 0) return MPI_ERR_ARG;
    if (buffer_find(scope, owner) >= 0) return MPI_ERR_BUFFER;
    if (grow_array((void **)&attached, &attached_cap, num_attached + 1, sizeof(*attached)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
    attached[num_attached++] = (struct attached_buffer){ scope, owner, buffer, buffer == MPI_BUFFER_AUTOMATIC ? 0 : size };
    return MPI_SUCCESS;
}

/* Detach the buffer and return its address and size. The standard leaves a detach without
 * an attached buffer open; the stub returns a null address and size 0, so that cleanup code
 * may detach unconditionally. */
static int buffer_detach(enum buffer_scope scope, intptr_t owner, void *buffer_addr, MPI_Count *size) {
    if (!buffer_addr) return MPI_ERR_ARG;
    int i = buffer_find(scope, owner);
    if (i < 0) { *(void **)buffer_addr = NULL; *size = 0; return MPI_SUCCESS; }
    *(void **)buffer_addr = attached[i].addr;
    *size = attached[i].size;
    attached[i] = attached[--num_attached];
    return MPI_SUCCESS;
}

/* The int form of buffer_detach: a size an int cannot hold is MPI_UNDEFINED. */
static int buffer_detach_int(enum buffer_scope scope, intptr_t owner, void *buffer_addr, int *size) {
    if (!size) return MPI_ERR_ARG;
    MPI_Count c = 0;
    int err = buffer_detach(scope, owner, buffer_addr, &c);
    if (err == MPI_SUCCESS) *size = c > INT_MAX ? MPI_UNDEFINED : (int)c;
    return err;
}

/* A freed communicator or a finalized session keeps no buffer. */
static void buffer_drop(enum buffer_scope scope, intptr_t owner) {
    int i = buffer_find(scope, owner);
    if (i >= 0) attached[i] = attached[--num_attached];
}

/* The flush functions: every message has left the buffer already. */
static int buffer_iflush(MPI_Request *request) {
    if (!request) return MPI_ERR_ARG;
    *request = (MPI_Request)(intptr_t)DUMMY_REQUEST_ID;
    return MPI_SUCCESS;
}

/* =========================================================================
 * Implementation of MPI_ Functions
 * ========================================================================= */
int MPI_Abi_get_fortran_booleans(int logical_size, void *logical_true, void *logical_false, int *is_set) { if(is_set)*is_set=0; return MPI_SUCCESS; }
int MPI_Abi_get_fortran_info(MPI_Info *info) { if(info)*info=MPI_INFO_NULL; return MPI_SUCCESS; }
int MPI_Abi_get_info(MPI_Info *info) {
    if (!info) return MPI_ERR_ARG;
    /* The predefined keys of MPI-5.0 Section 20.3: the sizes in bytes of the integer types
     * that the ABI leaves to the platform. */
    char aint[24], count[24], offset[24];
    snprintf(aint, sizeof(aint), "%zu", sizeof(MPI_Aint));
    snprintf(count, sizeof(count), "%zu", sizeof(MPI_Count));
    snprintf(offset, sizeof(offset), "%zu", sizeof(MPI_Offset));
    const char *const keys[] = {"mpi_aint_size", "mpi_count_size", "mpi_offset_size"};
    const char *const values[] = {aint, count, offset};
    return info_new(info, 3, keys, values);
}
int MPI_Abi_get_version(int *abi_major, int *abi_minor) { if(abi_major)*abi_major=MPI_ABI_VERSION; if(abi_minor)*abi_minor=MPI_ABI_SUBVERSION; return MPI_SUCCESS; }
int MPI_Abi_set_fortran_booleans(int logical_size, void *logical_true, void *logical_false) { return MPI_SUCCESS; }
int MPI_Abi_set_fortran_info(MPI_Info info) { return MPI_SUCCESS; }

/* The exit status keeps only the low 8 bits of errorcode. A nonzero code whose low bits are
 * all zero, such as the first user error class 0x4000, ends the process with status 1, so
 * that it does not look like success. */
int MPI_Abort(MPI_Comm comm, int errorcode) {
    exit(errorcode != 0 && (errorcode & 0xff) == 0 ? 1 : errorcode);
    return MPI_SUCCESS;
}

int MPI_Accumulate(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win) { return rma_accumulate(origin_addr, origin_count, origin_datatype, NULL, 0, MPI_DATATYPE_NULL, target_rank, target_disp, target_count, target_datatype, op, win); }
int MPI_Accumulate_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win) { return rma_accumulate(origin_addr, origin_count, origin_datatype, NULL, 0, MPI_DATATYPE_NULL, target_rank, target_disp, target_count, target_datatype, op, win); }

int MPI_Alloc_mem(MPI_Aint size, MPI_Info info, void *baseptr) { if(baseptr)*(void**)baseptr=malloc(size); return MPI_SUCCESS; }

int MPI_Allgather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Gather(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, 0, comm); }
int MPI_Allgather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Gather_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, 0, comm); }
int MPI_Allgather_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLGATHER, sendbuf, sendcount, 0, sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, 0, comm, request); }
int MPI_Allgather_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLGATHER, sendbuf, sendcount, 0, sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, 0, comm, request); }

int MPI_Allgatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm) {
    if (is_in_place(sendbuf)) return MPI_SUCCESS;
    return typed_copy(sendbuf, sendcount, sendtype, BUF_AT(recvbuf, (displs ? displs[0] : 0) * get_type_extent(recvtype)), recvcounts ? recvcounts[0] : 0, recvtype);
}
int MPI_Allgatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm) {
    if (is_in_place(sendbuf)) return MPI_SUCCESS;
    return typed_copy(sendbuf, sendcount, sendtype, BUF_AT(recvbuf, (displs ? displs[0] : 0) * get_type_extent(recvtype)), recvcounts ? recvcounts[0] : 0, recvtype);
}
int MPI_Allgatherv_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLGATHERV, sendbuf, sendcount, 0, sendtype, recvbuf, FIRST(recvcounts, 0), FIRST(displs, 0), recvtype, MPI_OP_NULL, 0, comm, request); }
int MPI_Allgatherv_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLGATHERV, sendbuf, sendcount, 0, sendtype, recvbuf, FIRST(recvcounts, 0), FIRST(displs, 0), recvtype, MPI_OP_NULL, 0, comm, request); }

int MPI_Allreduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Reduce(sendbuf, recvbuf, count, datatype, op, 0, comm); }
int MPI_Allreduce_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Reduce_c(sendbuf, recvbuf, count, datatype, op, 0, comm); }
int MPI_Allreduce_init(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLREDUCE, sendbuf, count, 0, datatype, recvbuf, count, 0, datatype, op, 0, comm, request); }
int MPI_Allreduce_init_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLREDUCE, sendbuf, count, 0, datatype, recvbuf, count, 0, datatype, op, 0, comm, request); }

int MPI_Alltoall(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return is_in_place(sendbuf) ? MPI_SUCCESS : typed_copy(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype); }
int MPI_Alltoall_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return is_in_place(sendbuf) ? MPI_SUCCESS : typed_copy(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype); }
int MPI_Alltoall_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLTOALL, sendbuf, sendcount, 0, sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, 0, comm, request); }
int MPI_Alltoall_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLTOALL, sendbuf, sendcount, 0, sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, 0, comm, request); }

int MPI_Alltoallv(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm) { if (is_in_place(sendbuf)) return MPI_SUCCESS; return typed_copy(BUF_AT(sendbuf, (sdispls ? sdispls[0] : 0) * get_type_extent(sendtype)), sendcounts ? sendcounts[0] : 0, sendtype, BUF_AT(recvbuf, (rdispls ? rdispls[0] : 0) * get_type_extent(recvtype)), recvcounts ? recvcounts[0] : 0, recvtype); }
int MPI_Alltoallv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm) { if (is_in_place(sendbuf)) return MPI_SUCCESS; return typed_copy(BUF_AT(sendbuf, (sdispls ? sdispls[0] : 0) * get_type_extent(sendtype)), sendcounts ? sendcounts[0] : 0, sendtype, BUF_AT(recvbuf, (rdispls ? rdispls[0] : 0) * get_type_extent(recvtype)), recvcounts ? recvcounts[0] : 0, recvtype); }
int MPI_Alltoallv_init(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLTOALLV, sendbuf, FIRST(sendcounts, 0), FIRST(sdispls, 0), sendtype, recvbuf, FIRST(recvcounts, 0), FIRST(rdispls, 0), recvtype, MPI_OP_NULL, 0, comm, request); }
int MPI_Alltoallv_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLTOALLV, sendbuf, FIRST(sendcounts, 0), FIRST(sdispls, 0), sendtype, recvbuf, FIRST(recvcounts, 0), FIRST(rdispls, 0), recvtype, MPI_OP_NULL, 0, comm, request); }

int MPI_Alltoallw(const void *sendbuf, const int sendcounts[], const int sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const int rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm) { if (is_in_place(sendbuf)) return MPI_SUCCESS; return typed_copy(BUF_AT(sendbuf, sdispls ? sdispls[0] : 0), sendcounts ? sendcounts[0] : 0, sendtypes ? sendtypes[0] : MPI_BYTE, BUF_AT(recvbuf, rdispls ? rdispls[0] : 0), recvcounts ? recvcounts[0] : 0, recvtypes ? recvtypes[0] : MPI_BYTE); }
int MPI_Alltoallw_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm) { if (is_in_place(sendbuf)) return MPI_SUCCESS; return typed_copy(BUF_AT(sendbuf, sdispls ? sdispls[0] : 0), sendcounts ? sendcounts[0] : 0, sendtypes ? sendtypes[0] : MPI_BYTE, BUF_AT(recvbuf, rdispls ? rdispls[0] : 0), recvcounts ? recvcounts[0] : 0, recvtypes ? recvtypes[0] : MPI_BYTE); }
int MPI_Alltoallw_init(const void *sendbuf, const int sendcounts[], const int sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const int rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLTOALLW, sendbuf, FIRST(sendcounts, 0), FIRST(sdispls, 0), FIRST(sendtypes, MPI_BYTE), recvbuf, FIRST(recvcounts, 0), FIRST(rdispls, 0), FIRST(recvtypes, MPI_BYTE), MPI_OP_NULL, 0, comm, request); }
int MPI_Alltoallw_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_ALLTOALLW, sendbuf, FIRST(sendcounts, 0), FIRST(sdispls, 0), FIRST(sendtypes, MPI_BYTE), recvbuf, FIRST(recvcounts, 0), FIRST(rdispls, 0), FIRST(recvtypes, MPI_BYTE), MPI_OP_NULL, 0, comm, request); }

int MPI_Attr_delete(MPI_Comm comm, int keyval) { return MPI_Comm_delete_attr(comm, keyval); }
int MPI_Attr_get(MPI_Comm comm, int keyval, void *attribute_val, int *flag) { return MPI_Comm_get_attr(comm, keyval, attribute_val, flag); }
int MPI_Attr_put(MPI_Comm comm, int keyval, void *attribute_val) { return MPI_Comm_set_attr(comm, keyval, attribute_val); }

int MPI_Barrier(MPI_Comm comm) { return MPI_SUCCESS; }
int MPI_Barrier_init(MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_BARRIER, NULL, 0, 0, MPI_DATATYPE_NULL, NULL, 0, 0, MPI_DATATYPE_NULL, MPI_OP_NULL, 0, comm, request); }
int MPI_Bcast(void *buffer, int count, MPI_Datatype datatype, int root, MPI_Comm comm) { CHECK_ROOT(root); return MPI_SUCCESS; }
int MPI_Bcast_c(void *buffer, MPI_Count count, MPI_Datatype datatype, int root, MPI_Comm comm) { CHECK_ROOT(root); return MPI_SUCCESS; }
int MPI_Bcast_init(void *buffer, int count, MPI_Datatype datatype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_BCAST, NULL, 0, 0, MPI_DATATYPE_NULL, buffer, count, 0, datatype, MPI_OP_NULL, root, comm, request); }
int MPI_Bcast_init_c(void *buffer, MPI_Count count, MPI_Datatype datatype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_BCAST, NULL, 0, 0, MPI_DATATYPE_NULL, buffer, count, 0, datatype, MPI_OP_NULL, root, comm, request); }

int MPI_Bsend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Send(buf, count, datatype, dest, tag, comm); }
int MPI_Bsend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Send_c(buf, count, datatype, dest, tag, comm); }
int MPI_Bsend_init(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Send_init(buf, count, datatype, dest, tag, comm, request); }
int MPI_Bsend_init_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Send_init_c(buf, count, datatype, dest, tag, comm, request); }

int MPI_Buffer_attach(void *buffer, int size) { return buffer_attach(BUFFER_PROCESS, 0, buffer, size); }
int MPI_Buffer_attach_c(void *buffer, MPI_Count size) { return buffer_attach(BUFFER_PROCESS, 0, buffer, size); }
int MPI_Buffer_detach(void *buffer_addr, int *size) { return buffer_detach_int(BUFFER_PROCESS, 0, buffer_addr, size); }
int MPI_Buffer_detach_c(void *buffer_addr, MPI_Count *size) { if (!size) return MPI_ERR_ARG; return buffer_detach(BUFFER_PROCESS, 0, buffer_addr, size); }
int MPI_Buffer_flush(void) { return MPI_SUCCESS; }
int MPI_Buffer_iflush(MPI_Request *request) { return buffer_iflush(request); }
/* Cancel a send or receive that has not matched. A cancelled request never matches. The
 * MPI_Wait or MPI_Test call that completes the request sets the cancelled flag in the
 * status. The function leaves matched, collective and persistent requests unchanged. */
int MPI_Cancel(MPI_Request *request) {
    if (!request || *request == MPI_REQUEST_NULL || greq_stale(*request)) return MPI_ERR_REQUEST;
    int gi = greq_of(*request);
    if (gi >= 0) {
        MPI_Grequest_cancel_function *cancel_fn = greqs[gi].cancel_fn;
        return cancel_fn ? cancel_fn(greqs[gi].extra_state, greqs[gi].complete) : MPI_SUCCESS;
    }
    int i;
    if (p2p_of(*request, &i)) p2p_cancel(i);
    return MPI_SUCCESS;
}

int MPI_Cart_coords(MPI_Comm comm, int rank, int maxdims, int coords[]) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_CART);
    if (!t) return MPI_ERR_TOPOLOGY;
    if (rank != 0) return MPI_ERR_RANK;
    for (int d = 0; d < maxdims && d < t->ndims; d++) coords[d] = 0;
    return MPI_SUCCESS;
}
int MPI_Cart_create(MPI_Comm comm_old, int ndims, const int dims[], const int periods[], int reorder, MPI_Comm *comm_cart) {
    CHECK_COMM(comm_old);
    if (!comm_cart) return MPI_ERR_ARG;
    if (ndims < 0) return MPI_ERR_DIMS;
    long long nprocs = 1;
    for (int d = 0; d < ndims; d++) {
        if (dims[d] < 0) return MPI_ERR_DIMS;
        nprocs *= dims[d];
        if (nprocs > 1) return MPI_ERR_ARG; /* the grid needs more processes than comm_old has */
    }
    if (nprocs == 0) { *comm_cart = MPI_COMM_NULL; return MPI_SUCCESS; } /* not in the grid */
    struct comm_topo *t = (struct comm_topo *)calloc(1, sizeof(*t));
    if (!t || !copy_ints(&t->dims, dims, ndims) || !copy_ints(&t->periods, periods, ndims)) { topo_free(t); return MPI_ERR_NO_MEM; }
    t->kind = MPI_CART;
    t->ndims = ndims;
    for (int d = 0; d < ndims; d++) t->periods[d] = periods[d] != 0;
    return create_topo_comm(comm_old, t, comm_cart);
}
int MPI_Cart_get(MPI_Comm comm, int maxdims, int dims[], int periods[], int coords[]) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_CART);
    if (!t) return MPI_ERR_TOPOLOGY;
    for (int d = 0; d < maxdims && d < t->ndims; d++) { dims[d] = t->dims[d]; periods[d] = t->periods[d]; coords[d] = 0; }
    return MPI_SUCCESS;
}
int MPI_Cart_map(MPI_Comm comm, int ndims, const int dims[], const int periods[], int *newrank) {
    if (ndims < 0) return MPI_ERR_DIMS;
    long long nprocs = 1;
    for (int d = 0; d < ndims; d++) {
        if (dims[d] < 0) return MPI_ERR_DIMS;
        nprocs *= dims[d];
        if (nprocs > 1) return MPI_ERR_ARG;
    }
    if (newrank) *newrank = nprocs == 1 ? 0 : MPI_UNDEFINED;
    return MPI_SUCCESS;
}
int MPI_Cart_rank(MPI_Comm comm, const int coords[], int *rank) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_CART);
    if (!t) return MPI_ERR_TOPOLOGY;
    /* A periodic dimension wraps every coordinate to 0; a non-periodic one has only 0. */
    for (int d = 0; d < t->ndims; d++)
        if (!t->periods[d] && coords[d] != 0) return MPI_ERR_ARG;
    if (rank) *rank = 0;
    return MPI_SUCCESS;
}
int MPI_Cart_shift(MPI_Comm comm, int direction, int disp, int *rank_source, int *rank_dest) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_CART);
    if (!t) return MPI_ERR_TOPOLOGY;
    if (direction < 0 || direction >= t->ndims) return MPI_ERR_ARG;
    /* Every dimension has length 1: a nonzero shift leaves the grid unless it wraps. */
    int neighbor = (disp == 0 || t->periods[direction]) ? 0 : MPI_PROC_NULL;
    if (rank_source) *rank_source = neighbor;
    if (rank_dest) *rank_dest = neighbor;
    return MPI_SUCCESS;
}
int MPI_Cart_sub(MPI_Comm comm, const int remain_dims[], MPI_Comm *newcomm) {
    CHECK_COMM(comm);
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_CART);
    if (!t) return MPI_ERR_TOPOLOGY;
    if (!newcomm) return MPI_ERR_ARG;
    struct comm_topo *sub = (struct comm_topo *)calloc(1, sizeof(*sub));
    if (!sub) return MPI_ERR_NO_MEM;
    sub->kind = MPI_CART;
    if (t->ndims > 0) {
        sub->dims = (int *)malloc((size_t)t->ndims * sizeof(int));
        sub->periods = (int *)malloc((size_t)t->ndims * sizeof(int));
        if (!sub->dims || !sub->periods) { topo_free(sub); return MPI_ERR_NO_MEM; }
    }
    for (int d = 0; d < t->ndims; d++) {
        if (!remain_dims[d]) continue;
        sub->dims[sub->ndims] = t->dims[d];
        sub->periods[sub->ndims] = t->periods[d];
        sub->ndims++;
    }
    return create_topo_comm(comm, sub, newcomm);
}
int MPI_Cartdim_get(MPI_Comm comm, int *ndims) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_CART);
    if (!t) return MPI_ERR_TOPOLOGY;
    if (ndims) *ndims = t->ndims;
    return MPI_SUCCESS;
}

int MPI_Close_port(const char *port_name) { return MPI_SUCCESS; }
int MPI_Comm_accept(const char *port_name, MPI_Info info, int root, MPI_Comm comm, MPI_Comm *newcomm) {
    CHECK_COMM(comm);
    if (!newcomm) return MPI_ERR_ARG;
    *newcomm = comm_new(comm);
    return *newcomm == MPI_COMM_NULL ? MPI_ERR_INTERN : MPI_SUCCESS;
}
int MPI_Comm_attach_buffer(MPI_Comm comm, void *buffer, int size) { CHECK_COMM(comm); return buffer_attach(BUFFER_COMM, (intptr_t)comm, buffer, size); }
int MPI_Comm_attach_buffer_c(MPI_Comm comm, void *buffer, MPI_Count size) { CHECK_COMM(comm); return buffer_attach(BUFFER_COMM, (intptr_t)comm, buffer, size); }
int MPI_Comm_call_errhandler(MPI_Comm comm, int errorcode) { CHECK_COMM(comm); return errhandler_call(OBJ_COMM, (intptr_t)comm, errorcode); }
int MPI_Comm_compare(MPI_Comm comm1, MPI_Comm comm2, int *result) { CHECK_COMM(comm1); CHECK_COMM(comm2); if (!result) return MPI_ERR_ARG; *result = comm1 == comm2 ? MPI_IDENT : MPI_CONGRUENT; return MPI_SUCCESS; }
int MPI_Comm_connect(const char *port_name, MPI_Info info, int root, MPI_Comm comm, MPI_Comm *newcomm) {
    CHECK_COMM(comm);
    if (!newcomm) return MPI_ERR_ARG;
    *newcomm = comm_new(comm);
    return *newcomm == MPI_COMM_NULL ? MPI_ERR_INTERN : MPI_SUCCESS;
}
int MPI_Comm_create(MPI_Comm comm, MPI_Group group, MPI_Comm *newcomm) {
    CHECK_COMM(comm);
    if (group == MPI_GROUP_NULL) return MPI_ERR_GROUP;
    if (!newcomm) return MPI_ERR_ARG;
    /* The process belongs to every group except MPI_GROUP_EMPTY, the only empty group. */
    if (group == MPI_GROUP_EMPTY) { *newcomm = MPI_COMM_NULL; return MPI_SUCCESS; }
    *newcomm = comm_new(comm);
    return *newcomm == MPI_COMM_NULL ? MPI_ERR_INTERN : MPI_SUCCESS;
}
int MPI_Comm_create_errhandler(MPI_Comm_errhandler_function *comm_errhandler_fn, MPI_Errhandler *errhandler) { return errhandler_create(OBJ_COMM, (void (*)(void))comm_errhandler_fn, errhandler); }
int MPI_Comm_create_from_group(MPI_Group group, const char *stringtag, MPI_Info info, MPI_Errhandler errhandler, MPI_Comm *newcomm) { return comm_from_group(group, group, errhandler, newcomm); }
int MPI_Comm_create_group(MPI_Comm comm, MPI_Group group, int tag, MPI_Comm *newcomm) {
    CHECK_COMM(comm);
    if (group == MPI_GROUP_NULL) return MPI_ERR_GROUP;
    if (!newcomm) return MPI_ERR_ARG;
    if (group == MPI_GROUP_EMPTY) { *newcomm = MPI_COMM_NULL; return MPI_SUCCESS; }
    *newcomm = comm_new(comm);
    return *newcomm == MPI_COMM_NULL ? MPI_ERR_INTERN : MPI_SUCCESS;
}
int MPI_Comm_create_keyval(MPI_Comm_copy_attr_function *comm_copy_attr_fn, MPI_Comm_delete_attr_function *comm_delete_attr_fn, int *comm_keyval, void *extra_state) {
    if (!comm_keyval) return MPI_ERR_ARG;
    struct keyval *kv = keyval_create(OBJ_COMM, comm_keyval, extra_state);
    if (!kv) return MPI_ERR_NO_MEM;
    kv->copy = comm_copy_attr_fn == MPI_COMM_NULL_COPY_FN ? COPY_NONE
             : comm_copy_attr_fn == MPI_COMM_DUP_FN       ? COPY_VALUE : COPY_CALL;
    kv->copy_fn.comm = comm_copy_attr_fn;
    kv->delete_fn.comm = comm_delete_attr_fn;
    return MPI_SUCCESS;
}
int MPI_Comm_delete_attr(MPI_Comm comm, int comm_keyval) {
    CHECK_COMM(comm);
    if (!keyval_lookup(OBJ_COMM, comm_keyval)) return MPI_ERR_KEYVAL;
    return attr_delete(OBJ_COMM, (intptr_t)comm, comm_keyval);
}
int MPI_Comm_detach_buffer(MPI_Comm comm, void *buffer_addr, int *size) { CHECK_COMM(comm); return buffer_detach_int(BUFFER_COMM, (intptr_t)comm, buffer_addr, size); }
int MPI_Comm_detach_buffer_c(MPI_Comm comm, void *buffer_addr, MPI_Count *size) { CHECK_COMM(comm); if (!size) return MPI_ERR_ARG; return buffer_detach(BUFFER_COMM, (intptr_t)comm, buffer_addr, size); }
int MPI_Comm_disconnect(MPI_Comm *comm) { return MPI_Comm_free(comm); }

int MPI_Comm_dup(MPI_Comm comm, MPI_Comm *newcomm) {
    CHECK_COMM(comm);
    if (!newcomm) return MPI_ERR_ARG;
    /* The duplicate keeps the topology of comm. */
    const struct comm_topo *t = comm_topology(comm);
    struct comm_topo *copy = NULL;
    if (t && !(copy = topo_dup(t))) return MPI_ERR_NO_MEM;
    MPI_Comm c = comm_new(comm);
    if (c == MPI_COMM_NULL) { topo_free(copy); return MPI_ERR_INTERN; }
    int new_cid = comm_index(c);
    *newcomm = c;
    set_comm_topology(new_cid, copy);
    int err = attr_copy_all(OBJ_COMM, (intptr_t)comm, (intptr_t)*newcomm);
    if (err != MPI_SUCCESS) {
        errhandler_detach(OBJ_COMM, (intptr_t)c);
        comm_active[new_cid] = 0;
        set_comm_topology(new_cid, NULL);
        *newcomm = MPI_COMM_NULL;
    }
    return err;
}
int MPI_Comm_dup_with_info(MPI_Comm comm, MPI_Info info, MPI_Comm *newcomm) { return MPI_Comm_dup(comm, newcomm); }
int MPI_Comm_flush_buffer(MPI_Comm comm) { CHECK_COMM(comm); return MPI_SUCCESS; }
/* MPI_COMM_NULL, a freed communicator, MPI_COMM_WORLD and MPI_COMM_SELF give
 * MPI_ERR_COMM. */
int MPI_Comm_free(MPI_Comm *comm) {
    if (!comm) return MPI_ERR_ARG;
    if (!comm_valid(*comm) || *comm == MPI_COMM_WORLD || *comm == MPI_COMM_SELF) return MPI_ERR_COMM;
    int c = (int)(intptr_t)*comm;
    /* The attribute delete callbacks run first, because the communicator, including its
     * topology, must stay valid inside them. If one fails, the communicator is not freed. */
    int err = attr_delete_all(OBJ_COMM, (intptr_t)*comm);
    if (err != MPI_SUCCESS) return err;
    if (c >= 0 && c < MAX_COMM_IDS) { comm_active[c] = 0; set_comm_topology(c, NULL); }
    buffer_drop(BUFFER_COMM, (intptr_t)*comm);
    drop_object_name(OBJ_COMM, (intptr_t)*comm);
    errhandler_detach(OBJ_COMM, (intptr_t)*comm);
    *comm = MPI_COMM_NULL;
    return MPI_SUCCESS;
}
int MPI_Comm_free_keyval(int *comm_keyval) { return keyval_free(OBJ_COMM, comm_keyval); }
int MPI_Comm_get_attr(MPI_Comm comm, int comm_keyval, void *attribute_val, int *flag) {
    CHECK_COMM(comm);
    if (!attribute_val || !flag) return MPI_ERR_ARG;
    /* The predefined attributes of Section 9.1.2, the deprecated MPI_HOST, and
     * MPI_LASTUSEDCODE (Section 9.5), which only MPI_COMM_WORLD has. MPI_APPNUM and
     * MPI_UNIVERSE_SIZE (Section 11.10) are optional and not set. */
    static int tag_ub = 32767, host = MPI_PROC_NULL, io = MPI_ANY_SOURCE, wtime_is_global = 1;
    int *predefined = comm_keyval == MPI_TAG_UB          ? &tag_ub
                    : comm_keyval == MPI_HOST            ? &host
                    : comm_keyval == MPI_IO              ? &io
                    : comm_keyval == MPI_WTIME_IS_GLOBAL ? &wtime_is_global
                    : comm_keyval == MPI_LASTUSEDCODE && comm == MPI_COMM_WORLD ? &last_used_code : NULL;
    if (predefined) { *(void **)attribute_val = predefined; *flag = 1; return MPI_SUCCESS; }
    if (comm_keyval == MPI_APPNUM || comm_keyval == MPI_LASTUSEDCODE || comm_keyval == MPI_UNIVERSE_SIZE) { *flag = 0; return MPI_SUCCESS; }
    return attr_get(OBJ_COMM, (intptr_t)comm, comm_keyval, attribute_val, flag);
}
int MPI_Comm_get_errhandler(MPI_Comm comm, MPI_Errhandler *errhandler) { CHECK_COMM(comm); return errhandler_get(OBJ_COMM, (intptr_t)comm, errhandler); }
int MPI_Comm_get_info(MPI_Comm comm, MPI_Info *info_used) { CHECK_COMM(comm); return no_hints_in_use(info_used); }
int MPI_Comm_get_name(MPI_Comm comm, char *comm_name, int *resultlen) {
    const char *default_name = comm == MPI_COMM_WORLD ? "MPI_COMM_WORLD"
                             : comm == MPI_COMM_SELF  ? "MPI_COMM_SELF"
                             : comm == MPI_COMM_NULL  ? "MPI_COMM_NULL" : "";
    return get_object_name(OBJ_COMM, (intptr_t)comm, default_name, comm_name, resultlen);
}
int MPI_Comm_get_parent(MPI_Comm *parent) { if(parent)*parent=MPI_COMM_NULL; return MPI_SUCCESS; }
int MPI_Comm_group(MPI_Comm comm, MPI_Group *group) { CHECK_COMM(comm); if (!group) return MPI_ERR_ARG; *group = (MPI_Group)(intptr_t)next_group_id++; return MPI_SUCCESS; }
/* The duplicate exists when the call returns, and the request is already complete; it is
 * still an active request, not MPI_REQUEST_NULL, which the caller completes with a wait or
 * test (Section 7.4.2). */
int MPI_Comm_idup(MPI_Comm comm, MPI_Comm *newcomm, MPI_Request *request) {
    if (!request) return MPI_ERR_ARG;
    int err = MPI_Comm_dup(comm, newcomm);
    if (err == MPI_SUCCESS) *request = (MPI_Request)(intptr_t)DUMMY_REQUEST_ID;
    return err;
}
int MPI_Comm_idup_with_info(MPI_Comm comm, MPI_Info info, MPI_Comm *newcomm, MPI_Request *request) { return MPI_Comm_idup(comm,newcomm,request); }
int MPI_Comm_iflush_buffer(MPI_Comm comm, MPI_Request *request) { CHECK_COMM(comm); return buffer_iflush(request); }
/* The new communicator has no parent, and starts with MPI_ERRORS_ARE_FATAL. */
int MPI_Comm_join(int fd, MPI_Comm *intercomm) {
    if (!intercomm) return MPI_ERR_ARG;
    *intercomm = comm_new(MPI_COMM_NULL);
    return *intercomm == MPI_COMM_NULL ? MPI_ERR_INTERN : MPI_SUCCESS;
}
int MPI_Comm_rank(MPI_Comm comm, int *rank) { CHECK_COMM(comm); if (!rank) return MPI_ERR_ARG; *rank = 0; return MPI_SUCCESS; }
int MPI_Comm_remote_group(MPI_Comm comm, MPI_Group *group) { CHECK_COMM(comm); if (!group) return MPI_ERR_ARG; *group = (MPI_Group)(intptr_t)next_group_id++; return MPI_SUCCESS; }
int MPI_Comm_remote_size(MPI_Comm comm, int *size) { CHECK_COMM(comm); if (!size) return MPI_ERR_ARG; *size = 1; return MPI_SUCCESS; }
int MPI_Comm_set_attr(MPI_Comm comm, int comm_keyval, void *attribute_val) {
    CHECK_COMM(comm);
    return attr_set(OBJ_COMM, (intptr_t)comm, comm_keyval, attribute_val);
}
int MPI_Comm_set_errhandler(MPI_Comm comm, MPI_Errhandler errhandler) { CHECK_COMM(comm); return errhandler_set(OBJ_COMM, (intptr_t)comm, errhandler); }
int MPI_Comm_set_info(MPI_Comm comm, MPI_Info info) { return MPI_SUCCESS; }
int MPI_Comm_set_name(MPI_Comm comm, const char *comm_name) {
    CHECK_COMM(comm);
    return set_object_name(OBJ_COMM, (intptr_t)comm, comm_name);
}
int MPI_Comm_size(MPI_Comm comm, int *size) { CHECK_COMM(comm); if (!size) return MPI_ERR_ARG; *size = 1; return MPI_SUCCESS; }
/* The stub has one process and no process manager, so it cannot start processes. Spawning
 * fails with MPI_ERR_SPAWN, as in an MPI run without a process manager, and every entry of
 * array_of_errcodes reports the failure. Invalid arguments still give their own error class.
 *
 * The error does not stop every caller from waiting: mpi4py.futures (as of mpi4py 4.1)
 * waits forever for its workers when the spawn fails. The mpi4py CI job therefore sets
 * MPI4PY_TEST_SPAWN=0, which skips the tests that spawn. */
static int spawn_fails(int nprocs, MPI_Comm *intercomm, int array_of_errcodes[]) {
    if (intercomm) *intercomm = MPI_COMM_NULL;
    if (array_of_errcodes != MPI_ERRCODES_IGNORE)
        for (int i = 0; i < nprocs; i++) array_of_errcodes[i] = MPI_ERR_SPAWN;
    return MPI_ERR_SPAWN;
}
int MPI_Comm_spawn(const char *command, char *argv[], int maxprocs, MPI_Info info, int root, MPI_Comm comm, MPI_Comm *intercomm, int array_of_errcodes[]) {
    CHECK_ROOT(root);
    if (maxprocs < 0) return MPI_ERR_ARG;
    return spawn_fails(maxprocs, intercomm, array_of_errcodes);
}
int MPI_Comm_spawn_multiple(int count, char *array_of_commands[], char **array_of_argv[], const int array_of_maxprocs[], const MPI_Info array_of_info[], int root, MPI_Comm comm, MPI_Comm *intercomm, int array_of_errcodes[]) {
    CHECK_ROOT(root);
    if (count < 0 || (count > 0 && !array_of_maxprocs)) return MPI_ERR_ARG;
    int nprocs = 0;
    for (int i = 0; i < count; i++) {
        if (array_of_maxprocs[i] < 0) return MPI_ERR_ARG;
        nprocs += array_of_maxprocs[i];
    }
    return spawn_fails(nprocs, intercomm, array_of_errcodes);
}
int MPI_Comm_split(MPI_Comm comm, int color, int key, MPI_Comm *newcomm) {
    CHECK_COMM(comm);
    if (!newcomm) return MPI_ERR_ARG;
    if (color == MPI_UNDEFINED) { *newcomm = MPI_COMM_NULL; return MPI_SUCCESS; }
    *newcomm = comm_new(comm);
    return *newcomm == MPI_COMM_NULL ? MPI_ERR_INTERN : MPI_SUCCESS;
}
/* With one process, a split either gives a communicator of that process or MPI_COMM_NULL.
 * The rules follow MPI-5.0 Section 7.4.2:
 * - MPI_COMM_TYPE_SHARED: the process shares memory with itself.
 * - MPI_COMM_TYPE_HW_GUIDED: the info key "mpi_hw_resource_type" must have a value the
 *   implementation recognizes. The stub recognizes only the reserved value
 *   "mpi_shared_memory", which the standard makes equivalent to MPI_COMM_TYPE_SHARED.
 * - MPI_COMM_TYPE_RESOURCE_GUIDED: as HW_GUIDED, or the key "mpi_pset_name" names one of
 *   the two process sets, "mpi://WORLD" and "mpi://SELF".
 * - MPI_COMM_TYPE_HW_UNGUIDED: the new group must be a strict subset of the old one, and a
 *   group of one process has none. */
int MPI_Comm_split_type(MPI_Comm comm, int split_type, int key, MPI_Info info, MPI_Comm *newcomm) {
    CHECK_COMM(comm);
    if (!newcomm) return MPI_ERR_ARG;
    int member;
    switch (split_type) {
        case MPI_UNDEFINED:
        case MPI_COMM_TYPE_HW_UNGUIDED:
            member = 0;
            break;
        case MPI_COMM_TYPE_SHARED:
            member = 1;
            break;
        case MPI_COMM_TYPE_HW_GUIDED:
            member = info_value_is(info, "mpi_hw_resource_type", "mpi_shared_memory");
            break;
        case MPI_COMM_TYPE_RESOURCE_GUIDED:
            member = info_value_is(info, "mpi_hw_resource_type", "mpi_shared_memory")
                  || info_value_is(info, "mpi_pset_name", "mpi://WORLD")
                  || info_value_is(info, "mpi_pset_name", "mpi://SELF");
            break;
        default:
            return MPI_ERR_ARG;
    }
    if (!member) { *newcomm = MPI_COMM_NULL; return MPI_SUCCESS; }
    *newcomm = comm_new(comm);
    return *newcomm == MPI_COMM_NULL ? MPI_ERR_INTERN : MPI_SUCCESS;
}
int MPI_Comm_test_inter(MPI_Comm comm, int *flag) { CHECK_COMM(comm); if (!flag) return MPI_ERR_ARG; *flag = 0; return MPI_SUCCESS; }

int MPI_Compare_and_swap(const void *origin_addr, const void *compare_addr, void *result_addr, MPI_Datatype datatype, int target_rank, MPI_Aint target_disp, MPI_Win win) {
    void *target;
    int err = rma_target(win, target_rank, target_disp, 1, datatype, &target);
    if (err != MPI_SUCCESS || !target) return err;
    /* The datatype is one predefined element (Section 12.3.6). */
    struct dtype *t = type_get(datatype);
    if (t->layout != LAYOUT_BASIC) return MPI_ERR_TYPE;
    size_t n = (size_t)t->size;
    char old[64];
    if (n > sizeof(old)) return MPI_ERR_TYPE;
    memcpy(old, target, n);
    if (memcmp(old, compare_addr, n) == 0) memmove(target, origin_addr, n);
    memcpy(result_addr, old, n);
    return MPI_SUCCESS;
}
/* Search for the most balanced way to write rest as a product of the m factors f[k..m-1],
 * each at most f[k-1], in non-increasing order. "Most balanced" means the smallest
 * difference between the largest and the smallest factor; among equally balanced splits,
 * the one with the smallest largest factor wins, because the search tries it first.
 * divs holds the divisors of the original number in increasing order.
 *
 * A search over divisors is needed because the simpler rule of giving each prime factor to
 * the smallest dimension can miss the most balanced split, which the MPI standard asks
 * for: it gives 18 x 10 for 180 nodes instead of 15 x 12. Traff and Lubbe show such
 * violations in common MPI libraries and describe a divisor search like this one:
 * J. L. Traff and F. D. Lubbe, "Specification guideline violations by MPI_Dims_create",
 * Proc. 22nd European MPI Users' Group Meeting (EuroMPI '15), ACM, 2015,
 * doi:10.1145/2802658.2802677. */
static void dims_search(const int *divs, int ndivs, int rest, int k, int m, int *f, int *best, int *best_spread) {
    if (k == m - 1) {
        if (k > 0 && rest > f[k - 1]) return;
        f[k] = rest;
        int spread = f[0] - f[m - 1];
        if (*best_spread < 0 || spread < *best_spread) {
            *best_spread = spread;
            for (int j = 0; j < m; j++) best[j] = f[j];
        }
        return;
    }
    for (int i = 0; i < ndivs; i++) {
        int d = divs[i];
        if (k > 0 && d > f[k - 1]) break;
        if (rest % d != 0) continue;
        /* The m - k remaining factors are at most d, so d^(m-k) must reach rest. */
        long long reach = 1;
        for (int j = 0; j < m - k && reach < rest; j++) reach *= d;
        if (reach < rest) continue;
        /* With f[0] fixed, the spread is at least f[0] - d. */
        if (*best_spread >= 0 && (k == 0 ? 0 : f[0] - d) > *best_spread) continue;
        f[k] = d;
        dims_search(divs, ndivs, rest / d, k + 1, m, f, best, best_spread);
    }
}

int MPI_Dims_create(int nnodes, int ndims, int dims[]) {
    if (ndims < 0) return MPI_ERR_DIMS;
    if (nnodes < 1) return MPI_ERR_ARG;
    long long fixed = 1;
    int nfree = 0;
    for (int d = 0; d < ndims; d++) {
        if (dims[d] < 0) return MPI_ERR_DIMS;
        if (dims[d] == 0) { nfree++; continue; }
        fixed *= dims[d];
        /* Stop before the product can overflow: it may never exceed nnodes. */
        if (fixed > nnodes) return MPI_ERR_DIMS;
    }
    if (nnodes % fixed != 0) return MPI_ERR_DIMS;
    int rest = (int)(nnodes / fixed);
    if (nfree == 0) return rest == 1 ? MPI_SUCCESS : MPI_ERR_DIMS;
    /* The divisors of rest in increasing order (an int has at most 1600 of them). */
    int *divs = (int *)malloc(2 * 1600 * sizeof(int));
    int *f = (int *)malloc((size_t)nfree * sizeof(int));
    int *best = (int *)malloc((size_t)nfree * sizeof(int));
    if (!divs || !f || !best) { free(divs); free(f); free(best); return MPI_ERR_NO_MEM; }
    int nsmall = 0, nlarge = 0, *large = divs + 1600;
    for (long long d = 1; d * d <= rest; d++) {
        if (rest % d != 0) continue;
        divs[nsmall++] = (int)d;
        if (d * d != rest) large[nlarge++] = (int)(rest / d);
    }
    for (int i = nlarge - 1; i >= 0; i--) divs[nsmall++] = large[i];
    int best_spread = -1;
    dims_search(divs, nsmall, rest, 0, nfree, f, best, &best_spread);
    for (int d = 0, k = 0; d < ndims; d++) if (dims[d] == 0) dims[d] = best[k++];
    free(divs); free(f); free(best);
    return MPI_SUCCESS;
}
int MPI_Dist_graph_create(MPI_Comm comm_old, int n, const int sources[], const int degrees[], const int destinations[], const int weights[], MPI_Info info, int reorder, MPI_Comm *comm_dist_graph) {
    CHECK_COMM(comm_old);
    if (!comm_dist_graph || n < 0) return MPI_ERR_ARG;
    /* Every edge joins rank 0 to itself, so rank 0 is the source and the destination of
     * all of them, in the order given. */
    int nedges = 0;
    for (int i = 0; i < n; i++) {
        if (degrees[i] < 0) return MPI_ERR_ARG;
        if (sources[i] != 0) return MPI_ERR_RANK;
        nedges += degrees[i];
    }
    for (int e = 0; e < nedges; e++) if (destinations[e] != 0) return MPI_ERR_RANK;
    struct comm_topo *t = (struct comm_topo *)calloc(1, sizeof(*t));
    if (!t) return MPI_ERR_NO_MEM;
    t->kind = MPI_DIST_GRAPH;
    t->indegree = t->outdegree = nedges;
    t->weighted = weights != MPI_UNWEIGHTED;
    int ok = copy_ints(&t->destinations, destinations, nedges);
    if (ok && nedges > 0) {
        /* The in-edges, in the same order: the source of edge e. */
        ok = (t->sources = (int *)malloc((size_t)nedges * sizeof(int))) != NULL;
        for (int i = 0, e = 0; ok && i < n; i++)
            for (int k = 0; k < degrees[i]; k++) t->sources[e++] = sources[i];
    }
    if (ok && t->weighted && weights != MPI_WEIGHTS_EMPTY)
        ok = copy_ints(&t->sourceweights, weights, nedges) && copy_ints(&t->destweights, weights, nedges);
    if (!ok) { topo_free(t); return MPI_ERR_NO_MEM; }
    return create_topo_comm(comm_old, t, comm_dist_graph);
}
int MPI_Dist_graph_create_adjacent(MPI_Comm comm_old, int indegree, const int sources[], const int sourceweights[], int outdegree, const int destinations[], const int destweights[], MPI_Info info, int reorder, MPI_Comm *comm_dist_graph) {
    CHECK_COMM(comm_old);
    if (!comm_dist_graph || indegree < 0 || outdegree < 0) return MPI_ERR_ARG;
    for (int i = 0; i < indegree; i++) if (sources[i] != 0) return MPI_ERR_RANK;
    for (int i = 0; i < outdegree; i++) if (destinations[i] != 0) return MPI_ERR_RANK;
    struct comm_topo *t = (struct comm_topo *)calloc(1, sizeof(*t));
    if (!t) return MPI_ERR_NO_MEM;
    t->kind = MPI_DIST_GRAPH;
    t->indegree = indegree;
    t->outdegree = outdegree;
    t->weighted = sourceweights != MPI_UNWEIGHTED && destweights != MPI_UNWEIGHTED;
    int ok = copy_ints(&t->sources, sources, indegree) && copy_ints(&t->destinations, destinations, outdegree);
    if (ok && t->weighted) {
        if (sourceweights != MPI_WEIGHTS_EMPTY) ok = copy_ints(&t->sourceweights, sourceweights, indegree);
        if (ok && destweights != MPI_WEIGHTS_EMPTY) ok = copy_ints(&t->destweights, destweights, outdegree);
    }
    if (!ok) { topo_free(t); return MPI_ERR_NO_MEM; }
    return create_topo_comm(comm_old, t, comm_dist_graph);
}
int MPI_Dist_graph_neighbors(MPI_Comm comm, int maxindegree, int sources[], int sourceweights[], int maxoutdegree, int destinations[], int destweights[]) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_DIST_GRAPH);
    if (!t) return MPI_ERR_TOPOLOGY;
    int want_sw = t->sourceweights && sourceweights && sourceweights != MPI_UNWEIGHTED;
    int want_dw = t->destweights && destweights && destweights != MPI_UNWEIGHTED;
    for (int i = 0; i < maxindegree && i < t->indegree; i++) {
        sources[i] = t->sources[i];
        if (want_sw) sourceweights[i] = t->sourceweights[i];
    }
    for (int i = 0; i < maxoutdegree && i < t->outdegree; i++) {
        destinations[i] = t->destinations[i];
        if (want_dw) destweights[i] = t->destweights[i];
    }
    return MPI_SUCCESS;
}
int MPI_Dist_graph_neighbors_count(MPI_Comm comm, int *indegree, int *outdegree, int *weighted) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_DIST_GRAPH);
    if (!t) return MPI_ERR_TOPOLOGY;
    if (indegree) *indegree = t->indegree;
    if (outdegree) *outdegree = t->outdegree;
    if (weighted) *weighted = t->weighted;
    return MPI_SUCCESS;
}


int MPI_Exscan(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_SUCCESS; }
int MPI_Exscan_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_SUCCESS; }
int MPI_Exscan_init(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_EXSCAN, sendbuf, count, 0, datatype, recvbuf, count, 0, datatype, op, 0, comm, request); }
int MPI_Exscan_init_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_EXSCAN, sendbuf, count, 0, datatype, recvbuf, count, 0, datatype, op, 0, comm, request); }
int MPI_Fetch_and_op(const void *origin_addr, void *result_addr, MPI_Datatype datatype, int target_rank, MPI_Aint target_disp, MPI_Op op, MPI_Win win) { return rma_accumulate(origin_addr, 1, datatype, result_addr, 1, datatype, target_rank, target_disp, 1, datatype, op, win); }

int MPI_File_call_errhandler(MPI_File fh, int errorcode) { CHECK_FILE_OR_NULL(fh); return errhandler_call(OBJ_FILE, (intptr_t)fh, errorcode); }
int MPI_File_close(MPI_File *fh) {
    if (!fh) return MPI_ERR_ARG;
    struct mpi_file *f = file_get(*fh);
    if (!f) return MPI_ERR_FILE;
    int err = close(f->fd) == 0 ? MPI_SUCCESS : file_errno(errno);
    if ((f->amode & MPI_MODE_DELETE_ON_CLOSE) && unlink(f->filename) != 0 && err == MPI_SUCCESS) err = file_errno(errno);
    type_release(f->etype);
    type_release(f->filetype);
    free(f->runs);
    free(f->filename);
    free(f);
    files[(intptr_t)*fh - FILE_HANDLE_OFFSET] = NULL;
    errhandler_detach(OBJ_FILE, (intptr_t)*fh);
    *fh = MPI_FILE_NULL;
    return err;
}
int MPI_File_create_errhandler(MPI_File_errhandler_function *file_errhandler_fn, MPI_Errhandler *errhandler) { return errhandler_create(OBJ_FILE, (void (*)(void))file_errhandler_fn, errhandler); }
int MPI_File_delete(const char *filename, MPI_Info info) { if (!filename) return MPI_ERR_ARG; return unlink(filename) == 0 ? MPI_SUCCESS : file_errno(errno); }
int MPI_File_get_amode(MPI_File fh, int *amode) { struct mpi_file *f = file_get(fh); if (!f) return MPI_ERR_FILE; if (!amode) return MPI_ERR_ARG; *amode = f->amode; return MPI_SUCCESS; }
int MPI_File_get_atomicity(MPI_File fh, int *flag) { struct mpi_file *f = file_get(fh); if (!f) return MPI_ERR_FILE; if (!flag) return MPI_ERR_ARG; *flag = f->atomicity; return MPI_SUCCESS; }
int MPI_File_get_byte_offset(MPI_File fh, MPI_Offset offset, MPI_Offset *disp) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (!disp || offset < 0) return MPI_ERR_ARG;
    *disp = view_offset(f, view_locate(f, offset * f->etype->size));
    return MPI_SUCCESS;
}
int MPI_File_get_errhandler(MPI_File file, MPI_Errhandler *errhandler) { CHECK_FILE_OR_NULL(file); return errhandler_get(OBJ_FILE, (intptr_t)file, errhandler); }
int MPI_File_get_group(MPI_File fh, MPI_Group *group) {
    /* The group of the communicator the file was opened with, which holds the one process. */
    CHECK_FILE(fh);
    if (!group) return MPI_ERR_ARG;
    *group = (MPI_Group)(intptr_t)next_group_id++;
    return MPI_SUCCESS;
}
int MPI_File_get_info(MPI_File fh, MPI_Info *info_used) { CHECK_FILE(fh); return no_hints_in_use(info_used); }
int MPI_File_get_position(MPI_File fh, MPI_Offset *offset) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (!offset) return MPI_ERR_ARG;
    if (f->amode & MPI_MODE_SEQUENTIAL) return MPI_ERR_UNSUPPORTED_OPERATION;
    *offset = f->pos / f->etype->size;
    return MPI_SUCCESS;
}
int MPI_File_get_position_shared(MPI_File fh, MPI_Offset *offset) { struct mpi_file *f = file_get(fh); if (!f) return MPI_ERR_FILE; if (!offset) return MPI_ERR_ARG; *offset = f->shared_pos / f->etype->size; return MPI_SUCCESS; }
int MPI_File_get_size(MPI_File fh, MPI_Offset *size) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (!size) return MPI_ERR_ARG;
    struct stat st;
    if (fstat(f->fd, &st) != 0) return file_errno(errno);
    *size = (MPI_Offset)st.st_size;
    return MPI_SUCCESS;
}
int MPI_File_get_type_extent(MPI_File fh, MPI_Datatype datatype, MPI_Aint *extent) { CHECK_FILE(fh); struct dtype *t = type_get(datatype); if (!t) return MPI_ERR_TYPE; if (!extent) return MPI_ERR_ARG; *extent = t->ub - t->lb; return MPI_SUCCESS; }
int MPI_File_get_type_extent_c(MPI_File fh, MPI_Datatype datatype, MPI_Count *extent) { CHECK_FILE(fh); struct dtype *t = type_get(datatype); if (!t) return MPI_ERR_TYPE; if (!extent) return MPI_ERR_ARG; *extent = t->ub - t->lb; return MPI_SUCCESS; }
int MPI_File_get_view(MPI_File fh, MPI_Offset *disp, MPI_Datatype *etype, MPI_Datatype *filetype, char *datarep) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (!disp || !etype || !filetype || !datarep) return MPI_ERR_ARG;
    int err = view_type_handle(f->etype, etype);
    if (err != MPI_SUCCESS) return err;
    err = view_type_handle(f->filetype, filetype);
    if (err != MPI_SUCCESS) return err;
    *disp = f->disp;
    strcpy(datarep, f->datarep);
    return MPI_SUCCESS;
}
int MPI_File_iread(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iread_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iread_all(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iread_all_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iread_at(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iread_at_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iread_at_all(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iread_at_all_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iread_shared(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iread_shared_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 0, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite_all(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite_all_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite_at(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite_at_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite_at_all(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite_at_all_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite_shared(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_iwrite_shared_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { if (!request) return MPI_ERR_ARG; MPI_Count done = 0; int err = file_io(fh, 1, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); return file_request(err, done, request); }
int MPI_File_open(MPI_Comm comm, const char *filename, int amode, MPI_Info info, MPI_File *fh) {
    CHECK_COMM(comm);
    if (!fh || !filename) return MPI_ERR_ARG;
    /* Exactly one of the access modes; MPI_MODE_RDONLY with MPI_MODE_CREATE or
     * MPI_MODE_EXCL, and MPI_MODE_RDWR with MPI_MODE_SEQUENTIAL, are erroneous (Section 14.2.1). */
    int access = amode & (MPI_MODE_RDONLY | MPI_MODE_WRONLY | MPI_MODE_RDWR);
    if (access != MPI_MODE_RDONLY && access != MPI_MODE_WRONLY && access != MPI_MODE_RDWR) return MPI_ERR_AMODE;
    if ((amode & MPI_MODE_RDONLY) && (amode & (MPI_MODE_CREATE | MPI_MODE_EXCL))) return MPI_ERR_AMODE;
    if ((amode & MPI_MODE_RDWR) && (amode & MPI_MODE_SEQUENTIAL)) return MPI_ERR_AMODE;
    int flags = access == MPI_MODE_RDWR ? O_RDWR : access == MPI_MODE_WRONLY ? O_WRONLY : O_RDONLY;
    if (amode & MPI_MODE_CREATE) flags |= O_CREAT;
    if (amode & MPI_MODE_EXCL) flags |= O_EXCL;
#ifdef O_BINARY
    flags |= O_BINARY;
#endif
    /* MPI_MODE_APPEND only moves the initial file pointers to the end; with O_APPEND, a
     * write at an explicit offset would go to the end too. */
    int i = 0;
    while (i < num_files && files[i]) i++;
    if (i == num_files && grow_array((void **)&files, &files_cap, num_files + 1, sizeof(*files)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
    struct mpi_file *f = (struct mpi_file *)calloc(1, sizeof(*f));
    char *name = f ? (char *)malloc(strlen(filename) + 1) : NULL;
    if (!name) { free(f); return MPI_ERR_NO_MEM; }
    strcpy(name, filename);
    int fd = open(filename, flags, 0666);
    if (fd < 0) { int err = file_errno(errno); free(name); free(f); return err; }
    f->fd = fd;
    f->amode = amode;
    f->filename = name;
    struct dtype *byte = type_get(MPI_BYTE);
    int err = view_set(f, 0, byte, byte, "native");
    struct stat st;
    if (err == MPI_SUCCESS && (amode & MPI_MODE_APPEND)) {
        if (fstat(fd, &st) == 0) f->pos = f->shared_pos = (MPI_Offset)st.st_size;
        else err = file_errno(errno);
    }
    if (err != MPI_SUCCESS) { close(fd); free(f->runs); free(name); free(f); return err; }
    if (i == num_files) num_files++;
    files[i] = f;
    *fh = (MPI_File)(intptr_t)(FILE_HANDLE_OFFSET + i);
    /* A new file gets the default file error handler, the one of MPI_FILE_NULL (Section 14.7). */
    errhandler_inherit(OBJ_FILE, (intptr_t)*fh, (intptr_t)MPI_FILE_NULL);
    return MPI_SUCCESS;
}
int MPI_File_preallocate(MPI_File fh, MPI_Offset size) {
    /* Preallocation never shrinks the file (Section 14.2.5). */
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (size < 0) return MPI_ERR_ARG;
    struct stat st;
    if (fstat(f->fd, &st) != 0) return file_errno(errno);
    if ((MPI_Offset)st.st_size >= size) return MPI_SUCCESS;
    return ftruncate(f->fd, (off_t)size) == 0 ? MPI_SUCCESS : file_errno(errno);
}
int MPI_File_read(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_all(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_all_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_all_begin(MPI_File fh, void *buf, int count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_READ_ALL, PTR_INDIVIDUAL, 0, buf, count, datatype); }
int MPI_File_read_all_begin_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_READ_ALL, PTR_INDIVIDUAL, 0, buf, count, datatype); }
int MPI_File_read_all_end(MPI_File fh, void *buf, MPI_Status *status) { return file_split_end(fh, SPLIT_READ_ALL, buf, status); }
int MPI_File_read_at(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_at_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_at_all(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_at_all_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_at_all_begin(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_READ_AT_ALL, PTR_EXPLICIT, offset, buf, count, datatype); }
int MPI_File_read_at_all_begin_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_READ_AT_ALL, PTR_EXPLICIT, offset, buf, count, datatype); }
int MPI_File_read_at_all_end(MPI_File fh, void *buf, MPI_Status *status) { return file_split_end(fh, SPLIT_READ_AT_ALL, buf, status); }
int MPI_File_read_ordered(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_ordered_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_ordered_begin(MPI_File fh, void *buf, int count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_READ_ORDERED, PTR_SHARED, 0, buf, count, datatype); }
int MPI_File_read_ordered_begin_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_READ_ORDERED, PTR_SHARED, 0, buf, count, datatype); }
int MPI_File_read_ordered_end(MPI_File fh, void *buf, MPI_Status *status) { return file_split_end(fh, SPLIT_READ_ORDERED, buf, status); }
int MPI_File_read_shared(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_read_shared_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 0, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_seek(MPI_File fh, MPI_Offset offset, int whence) { return file_seek(fh, offset, whence, 0); }
int MPI_File_seek_shared(MPI_File fh, MPI_Offset offset, int whence) { return file_seek(fh, offset, whence, 1); }
int MPI_File_set_atomicity(MPI_File fh, int flag) { struct mpi_file *f = file_get(fh); if (!f) return MPI_ERR_FILE; f->atomicity = flag != 0; return MPI_SUCCESS; }
int MPI_File_set_errhandler(MPI_File file, MPI_Errhandler errhandler) { CHECK_FILE_OR_NULL(file); return errhandler_set(OBJ_FILE, (intptr_t)file, errhandler); }
int MPI_File_set_info(MPI_File fh, MPI_Info info) { CHECK_FILE(fh); return MPI_SUCCESS; }
int MPI_File_set_size(MPI_File fh, MPI_Offset size) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    if (size < 0) return MPI_ERR_ARG;
    return ftruncate(f->fd, (off_t)size) == 0 ? MPI_SUCCESS : file_errno(errno);
}
int MPI_File_set_view(MPI_File fh, MPI_Offset disp, MPI_Datatype etype, MPI_Datatype filetype, const char *datarep, MPI_Info info) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    struct dtype *e = type_get(etype), *t = type_get(filetype);
    if (!e || !t) return MPI_ERR_TYPE;
    int err = datarep_check(datarep);
    if (err != MPI_SUCCESS) return err;
    /* MPI_DISPLACEMENT_CURRENT, the position of the shared file pointer, is only for files
     * opened with MPI_MODE_SEQUENTIAL (Section 14.3). */
    if (disp == MPI_DISPLACEMENT_CURRENT) {
        if (!(f->amode & MPI_MODE_SEQUENTIAL)) return MPI_ERR_ARG;
        disp = view_offset(f, view_locate(f, f->shared_pos));
    } else if (disp < 0) return MPI_ERR_ARG;
    return view_set(f, disp, e, t, datarep);
}
int MPI_File_sync(MPI_File fh) {
    struct mpi_file *f = file_get(fh);
    if (!f) return MPI_ERR_FILE;
    /* Some file systems cannot sync, and say so with EINVAL; their data are not cached. */
    return fsync(f->fd) == 0 || errno == EINVAL ? MPI_SUCCESS : file_errno(errno);
}
int MPI_File_write(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_all(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_all_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_INDIVIDUAL, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_all_begin(MPI_File fh, const void *buf, int count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_WRITE_ALL, PTR_INDIVIDUAL, 0, buf, count, datatype); }
int MPI_File_write_all_begin_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_WRITE_ALL, PTR_INDIVIDUAL, 0, buf, count, datatype); }
int MPI_File_write_all_end(MPI_File fh, const void *buf, MPI_Status *status) { return file_split_end(fh, SPLIT_WRITE_ALL, buf, status); }
int MPI_File_write_at(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_at_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_at_all(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_at_all_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_EXPLICIT, offset, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_at_all_begin(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_WRITE_AT_ALL, PTR_EXPLICIT, offset, buf, count, datatype); }
int MPI_File_write_at_all_begin_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_WRITE_AT_ALL, PTR_EXPLICIT, offset, buf, count, datatype); }
int MPI_File_write_at_all_end(MPI_File fh, const void *buf, MPI_Status *status) { return file_split_end(fh, SPLIT_WRITE_AT_ALL, buf, status); }
int MPI_File_write_ordered(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_ordered_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_ordered_begin(MPI_File fh, const void *buf, int count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_WRITE_ORDERED, PTR_SHARED, 0, buf, count, datatype); }
int MPI_File_write_ordered_begin_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype) { return file_split_begin(fh, SPLIT_WRITE_ORDERED, PTR_SHARED, 0, buf, count, datatype); }
int MPI_File_write_ordered_end(MPI_File fh, const void *buf, MPI_Status *status) { return file_split_end(fh, SPLIT_WRITE_ORDERED, buf, status); }
int MPI_File_write_shared(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_File_write_shared_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { MPI_Count done = 0; int err = file_io(fh, 1, PTR_SHARED, 0, (void *)(uintptr_t)buf, count, datatype, &done); file_status(status, done); return err; }
int MPI_Register_datarep(const char *datarep, MPI_Datarep_conversion_function *read_conversion_fn, MPI_Datarep_conversion_function *write_conversion_fn, MPI_Datarep_extent_function *dtype_file_extent_fn, void *extra_state) { return datarep_register(datarep, read_conversion_fn != NULL || write_conversion_fn != NULL); }
int MPI_Register_datarep_c(const char *datarep, MPI_Datarep_conversion_function_c *read_conversion_fn, MPI_Datarep_conversion_function_c *write_conversion_fn, MPI_Datarep_extent_function *dtype_file_extent_fn, void *extra_state) { return datarep_register(datarep, read_conversion_fn != NULL || write_conversion_fn != NULL); }

int MPI_Finalize(void) {
    /* MPI-5.0 Section 11.2.4: MPI_Finalize first frees the attributes of MPI_COMM_SELF, in
     * the reverse order in which they were set, while MPI_Finalized still returns false. */
    int err = attr_delete_all(OBJ_COMM, (intptr_t)MPI_COMM_SELF);
    if (err != MPI_SUCCESS) return err;
    mpi_is_finalized = 1;
    return MPI_SUCCESS;
}
int MPI_Finalized(int *flag) { if(flag)*flag=mpi_is_finalized; return MPI_SUCCESS; }
int MPI_Free_mem(void *base) { free(base); return MPI_SUCCESS; }

int MPI_Gather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { CHECK_ROOT(root); return is_in_place(sendbuf) ? MPI_SUCCESS : typed_copy(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype); }
int MPI_Gather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { CHECK_ROOT(root); return MPI_Gather_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm); }
int MPI_Gather_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_GATHER, sendbuf, sendcount, 0, sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, root, comm, request); }
int MPI_Gather_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_GATHER, sendbuf, sendcount, 0, sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, root, comm, request); }

int MPI_Gatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, int root, MPI_Comm comm) { CHECK_ROOT(root); return MPI_Allgatherv_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm); }
int MPI_Gatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, int root, MPI_Comm comm) { CHECK_ROOT(root); return MPI_Allgatherv(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm); }
int MPI_Gatherv_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_GATHERV, sendbuf, sendcount, 0, sendtype, recvbuf, FIRST(recvcounts, 0), FIRST(displs, 0), recvtype, MPI_OP_NULL, root, comm, request); }
int MPI_Gatherv_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_GATHERV, sendbuf, sendcount, 0, sendtype, recvbuf, FIRST(recvcounts, 0), FIRST(displs, 0), recvtype, MPI_OP_NULL, root, comm, request); }

int MPI_Get(void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Win win) { return rma_get(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win); }
int MPI_Get_accumulate(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, void *result_addr, int result_count, MPI_Datatype result_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win) { return rma_accumulate(origin_addr, origin_count, origin_datatype, result_addr, result_count, result_datatype, target_rank, target_disp, target_count, target_datatype, op, win); }
int MPI_Get_accumulate_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, void *result_addr, MPI_Count result_count, MPI_Datatype result_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win) { return rma_accumulate(origin_addr, origin_count, origin_datatype, result_addr, result_count, result_datatype, target_rank, target_disp, target_count, target_datatype, op, win); }
int MPI_Get_address(const void *location, MPI_Aint *address) { if(address)*address=(MPI_Aint)location; return MPI_SUCCESS; }
int MPI_Get_c(void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Win win) { return rma_get(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win); }

int MPI_Get_count(const MPI_Status *status, MPI_Datatype datatype, int *count) {
    MPI_Count c = 0;
    int err = MPI_Get_count_c(status, datatype, &c);
    if (err == MPI_SUCCESS && count) *count = c > INT_MAX ? MPI_UNDEFINED : (int)c;
    return err;
}
int MPI_Get_count_c(const MPI_Status *status, MPI_Datatype datatype, MPI_Count *count) {
    if (!type_get(datatype)) return MPI_ERR_TYPE;
    if (!status || status == MPI_STATUS_IGNORE || !count) return MPI_ERR_ARG;
    MPI_Count bytes = get_status_count_impl(status);
    MPI_Count size = get_type_size(datatype);
    /* MPI_UNDEFINED if the data are not a whole number of elements (MPI-5.0 Section 3.2.5). */
    if (size == 0) *count = bytes == 0 ? 0 : MPI_UNDEFINED;
    else *count = bytes % size == 0 ? bytes / size : MPI_UNDEFINED;
    return MPI_SUCCESS;
}
/* The number of basic elements received, or MPI_UNDEFINED if the data end inside one
 * (MPI-5.0 Section 5.1.11). */
static int get_elements(const MPI_Status *status, MPI_Datatype datatype, MPI_Count *count) {
    struct dtype *t = type_get(datatype);
    if (!t) return MPI_ERR_TYPE;
    if (!status || status == MPI_STATUS_IGNORE || !count) return MPI_ERR_ARG;
    MPI_Count n = elements_in(t, get_status_count_impl(status));
    *count = n < 0 ? MPI_UNDEFINED : n;
    return MPI_SUCCESS;
}
int MPI_Get_elements(const MPI_Status *status, MPI_Datatype datatype, int *count) {
    MPI_Count n = 0;
    int err = get_elements(status, datatype, &n);
    if (err == MPI_SUCCESS && !count) err = MPI_ERR_ARG;
    if (err == MPI_SUCCESS) *count = n > INT_MAX ? MPI_UNDEFINED : (int)n;
    return err;
}
int MPI_Get_elements_c(const MPI_Status *status, MPI_Datatype datatype, MPI_Count *count) { return get_elements(status, datatype, count); }
int MPI_Get_elements_x(const MPI_Status *status, MPI_Datatype datatype, MPI_Count *count) { return get_elements(status, datatype, count); }

int MPI_Get_hw_resource_info(MPI_Info *hw_info) { if(hw_info)*hw_info=MPI_INFO_NULL; return MPI_SUCCESS; }
int MPI_Get_library_version(char *version, int *resultlen) { const char *ver="MPI Stub 1.0"; if(version)strncpy(version,ver,MPI_MAX_LIBRARY_VERSION_STRING); if(resultlen)*resultlen=strlen(ver); return MPI_SUCCESS; }
int MPI_Get_processor_name(char *name, int *resultlen) { const char* host="localhost"; if(name)strncpy(name,host,MPI_MAX_PROCESSOR_NAME); if(resultlen)*resultlen=strlen(host); return MPI_SUCCESS; }
int MPI_Get_version(int *version, int *subversion) { if(version)*version=5; if(subversion)*subversion=0; return MPI_SUCCESS; }

int MPI_Graph_create(MPI_Comm comm_old, int nnodes, const int indx[], const int edges[], int reorder, MPI_Comm *comm_graph) {
    CHECK_COMM(comm_old);
    if (!comm_graph) return MPI_ERR_ARG;
    if (nnodes < 0 || nnodes > 1) return MPI_ERR_ARG; /* more nodes than comm_old has processes */
    if (nnodes == 0) { *comm_graph = MPI_COMM_NULL; return MPI_SUCCESS; }
    int nedges = indx[nnodes - 1];
    if (nedges < 0) return MPI_ERR_ARG;
    for (int e = 0; e < nedges; e++)
        if (edges[e] < 0 || edges[e] >= nnodes) return MPI_ERR_ARG;
    struct comm_topo *t = (struct comm_topo *)calloc(1, sizeof(*t));
    if (!t || !copy_ints(&t->index, indx, nnodes) || !copy_ints(&t->edges, edges, nedges)) { topo_free(t); return MPI_ERR_NO_MEM; }
    t->kind = MPI_GRAPH;
    t->nnodes = nnodes;
    t->nedges = nedges;
    return create_topo_comm(comm_old, t, comm_graph);
}
int MPI_Graph_get(MPI_Comm comm, int maxindex, int maxedges, int indx[], int edges[]) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_GRAPH);
    if (!t) return MPI_ERR_TOPOLOGY;
    for (int i = 0; i < maxindex && i < t->nnodes; i++) indx[i] = t->index[i];
    for (int e = 0; e < maxedges && e < t->nedges; e++) edges[e] = t->edges[e];
    return MPI_SUCCESS;
}
int MPI_Graph_map(MPI_Comm comm, int nnodes, const int indx[], const int edges[], int *newrank) {
    if (nnodes < 0 || nnodes > 1) return MPI_ERR_ARG;
    if (newrank) *newrank = nnodes == 1 ? 0 : MPI_UNDEFINED;
    return MPI_SUCCESS;
}
int MPI_Graph_neighbors(MPI_Comm comm, int rank, int maxneighbors, int neighbors[]) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_GRAPH);
    if (!t) return MPI_ERR_TOPOLOGY;
    if (rank != 0) return MPI_ERR_RANK;
    for (int e = 0; e < maxneighbors && e < t->index[0]; e++) neighbors[e] = t->edges[e];
    return MPI_SUCCESS;
}
int MPI_Graph_neighbors_count(MPI_Comm comm, int rank, int *nneighbors) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_GRAPH);
    if (!t) return MPI_ERR_TOPOLOGY;
    if (rank != 0) return MPI_ERR_RANK;
    if (nneighbors) *nneighbors = t->index[0];
    return MPI_SUCCESS;
}
int MPI_Graphdims_get(MPI_Comm comm, int *nnodes, int *nedges) {
    const struct comm_topo *t = comm_topology_of_kind(comm, MPI_GRAPH);
    if (!t) return MPI_ERR_TOPOLOGY;
    if (nnodes) *nnodes = t->nnodes;
    if (nedges) *nedges = t->nedges;
    return MPI_SUCCESS;
}

int MPI_Grequest_complete(MPI_Request request) {
    int i = greq_of(request);
    if (i < 0 || greqs[i].complete) return MPI_ERR_REQUEST;
    greqs[i].complete = 1;
    return greqs[i].freed ? greq_release(i) : MPI_SUCCESS;
}
int MPI_Grequest_start(MPI_Grequest_query_function *query_fn, MPI_Grequest_free_function *free_fn, MPI_Grequest_cancel_function *cancel_fn, void *extra_state, MPI_Request *request) {
    if (!request) return MPI_ERR_ARG;
    int i = 0;
    while (i < num_greqs && greqs[i].live) i++;
    if (i == num_greqs) {
        if (num_greqs == GREQ_MAX) return MPI_ERR_NO_MEM;
        if (grow_array((void **)&greqs, &greqs_cap, num_greqs + 1, sizeof(*greqs)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
        greqs[num_greqs++].generation = 0;
    }
    int generation = greqs[i].generation;
    greqs[i] = (struct greq){ 1, generation, 0, 0, query_fn, free_fn, cancel_fn, extra_state };
    *request = (MPI_Request)(intptr_t)(GREQ_OFFSET + generation * GREQ_MAX + i);
    return MPI_SUCCESS;
}

/* Groups. With one process, a group is either MPI_GROUP_EMPTY or the group of that process,
 * which every other handle denotes. Every constructor whose result is empty returns
 * MPI_GROUP_EMPTY, so that the handle tells the two apart. */
#define CHECK_GROUP(g) do { if ((g) == MPI_GROUP_NULL) return MPI_ERR_GROUP; } while (0)
static int group_size(MPI_Group g) { return g == MPI_GROUP_EMPTY ? 0 : 1; }
static MPI_Group group_of_size(int size) { return size == 0 ? MPI_GROUP_EMPTY : (MPI_Group)(intptr_t)next_group_id++; }
/* The number of ranks the triplets (first, last, stride) of MPI_Group_range_incl and
 * MPI_Group_range_excl name, each a rank of a group of the given size (Section 7.3.2). */
static int group_range_count(int size, int n, int ranges[][3], int *count) {
    if (n < 0 || (n > 0 && !ranges)) return MPI_ERR_ARG;
    *count = 0;
    for (int i = 0; i < n; i++) {
        int first = ranges[i][0], last = ranges[i][1], stride = ranges[i][2];
        if (stride == 0) return MPI_ERR_ARG;
        if (first < 0 || first >= size || last < 0 || last >= size) return MPI_ERR_RANK;
        if ((stride > 0 && first <= last) || (stride < 0 && first >= last))
            *count += (last - first) / stride + 1;
    }
    /* A rank named twice is erroneous. */
    return *count > size ? MPI_ERR_RANK : MPI_SUCCESS;
}
/* The ranks of MPI_Group_incl and MPI_Group_excl: n distinct ranks of the group. */
static int group_rank_check(int size, int n, const int ranks[]) {
    if (n < 0 || n > size || (n > 0 && !ranks)) return n > size ? MPI_ERR_RANK : MPI_ERR_ARG;
    for (int i = 0; i < n; i++) if (ranks[i] < 0 || ranks[i] >= size) return MPI_ERR_RANK;
    return MPI_SUCCESS;
}

int MPI_Group_compare(MPI_Group group1, MPI_Group group2, int *result) {
    CHECK_GROUP(group1); CHECK_GROUP(group2);
    if (!result) return MPI_ERR_ARG;
    *result = group_size(group1) == group_size(group2) ? MPI_IDENT : MPI_UNEQUAL;
    return MPI_SUCCESS;
}
int MPI_Group_difference(MPI_Group group1, MPI_Group group2, MPI_Group *newgroup) { CHECK_GROUP(group1); CHECK_GROUP(group2); if (!newgroup) return MPI_ERR_ARG; *newgroup = group_of_size(group_size(group1) && !group_size(group2)); return MPI_SUCCESS; }
int MPI_Group_excl(MPI_Group group, int n, const int ranks[], MPI_Group *newgroup) {
    CHECK_GROUP(group);
    if (!newgroup) return MPI_ERR_ARG;
    int err = group_rank_check(group_size(group), n, ranks);
    if (err != MPI_SUCCESS) return err;
    *newgroup = group_of_size(group_size(group) - n);
    return MPI_SUCCESS;
}
int MPI_Group_free(MPI_Group *group) { if(group)*group=MPI_GROUP_NULL; return MPI_SUCCESS; }
int MPI_Group_from_session_pset(MPI_Session session, const char *pset_name, MPI_Group *newgroup) {
    CHECK_SESSION(session);
    if (!pset_name || !newgroup) return MPI_ERR_ARG;
    if (!is_pset(pset_name)) return MPI_ERR_ARG;
    *newgroup = (MPI_Group)(intptr_t)next_group_id++;
    return MPI_SUCCESS;
}
int MPI_Group_incl(MPI_Group group, int n, const int ranks[], MPI_Group *newgroup) {
    CHECK_GROUP(group);
    if (!newgroup) return MPI_ERR_ARG;
    int err = group_rank_check(group_size(group), n, ranks);
    if (err != MPI_SUCCESS) return err;
    *newgroup = group_of_size(n);
    return MPI_SUCCESS;
}
int MPI_Group_intersection(MPI_Group group1, MPI_Group group2, MPI_Group *newgroup) { CHECK_GROUP(group1); CHECK_GROUP(group2); if (!newgroup) return MPI_ERR_ARG; *newgroup = group_of_size(group_size(group1) && group_size(group2)); return MPI_SUCCESS; }
int MPI_Group_range_excl(MPI_Group group, int n, int ranges[][3], MPI_Group *newgroup) {
    CHECK_GROUP(group);
    if (!newgroup) return MPI_ERR_ARG;
    int count, err = group_range_count(group_size(group), n, ranges, &count);
    if (err != MPI_SUCCESS) return err;
    *newgroup = group_of_size(group_size(group) - count);
    return MPI_SUCCESS;
}
int MPI_Group_range_incl(MPI_Group group, int n, int ranges[][3], MPI_Group *newgroup) {
    CHECK_GROUP(group);
    if (!newgroup) return MPI_ERR_ARG;
    int count, err = group_range_count(group_size(group), n, ranges, &count);
    if (err != MPI_SUCCESS) return err;
    *newgroup = group_of_size(count);
    return MPI_SUCCESS;
}
int MPI_Group_rank(MPI_Group group, int *rank) { CHECK_GROUP(group); if (!rank) return MPI_ERR_ARG; *rank = group_size(group) ? 0 : MPI_UNDEFINED; return MPI_SUCCESS; }
int MPI_Group_size(MPI_Group group, int *size) { CHECK_GROUP(group); if (!size) return MPI_ERR_ARG; *size = group_size(group); return MPI_SUCCESS; }
int MPI_Group_translate_ranks(MPI_Group group1, int n, const int ranks1[], MPI_Group group2, int ranks2[]) {
    CHECK_GROUP(group1); CHECK_GROUP(group2);
    if (n < 0 || (n > 0 && (!ranks1 || !ranks2))) return MPI_ERR_ARG;
    for (int i = 0; i < n; i++) {
        if (ranks1[i] == MPI_PROC_NULL) { ranks2[i] = MPI_PROC_NULL; continue; }
        if (ranks1[i] < 0 || ranks1[i] >= group_size(group1)) return MPI_ERR_RANK;
        ranks2[i] = group_size(group2) ? ranks1[i] : MPI_UNDEFINED;
    }
    return MPI_SUCCESS;
}
int MPI_Group_union(MPI_Group group1, MPI_Group group2, MPI_Group *newgroup) { CHECK_GROUP(group1); CHECK_GROUP(group2); if (!newgroup) return MPI_ERR_ARG; *newgroup = group_of_size(group_size(group1) || group_size(group2)); return MPI_SUCCESS; }

int MPI_Iallgather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Allgather(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,comm); }
int MPI_Iallgather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Allgather_c(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,comm); }
int MPI_Iallgatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Allgatherv(sendbuf,sendcount,sendtype,recvbuf,recvcounts,displs,recvtype,comm); }
int MPI_Iallgatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Allgatherv_c(sendbuf,sendcount,sendtype,recvbuf,recvcounts,displs,recvtype,comm); }
int MPI_Iallreduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Allreduce(sendbuf,recvbuf,count,datatype,op,comm); }
int MPI_Iallreduce_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Allreduce_c(sendbuf,recvbuf,count,datatype,op,comm); }
int MPI_Ialltoall(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Alltoall(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,comm); }
int MPI_Ialltoall_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Alltoall_c(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,comm); }
int MPI_Ialltoallv(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Alltoallv(sendbuf,sendcounts,sdispls,sendtype,recvbuf,recvcounts,rdispls,recvtype,comm); }
int MPI_Ialltoallv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Alltoallv_c(sendbuf,sendcounts,sdispls,sendtype,recvbuf,recvcounts,rdispls,recvtype,comm); }
int MPI_Ialltoallw(const void *sendbuf, const int sendcounts[], const int sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const int rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Alltoallw(sendbuf,sendcounts,sdispls,sendtypes,recvbuf,recvcounts,rdispls,recvtypes,comm); }
int MPI_Ialltoallw_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Alltoallw_c(sendbuf,sendcounts,sdispls,sendtypes,recvbuf,recvcounts,rdispls,recvtypes,comm); }

int MPI_Ibarrier(MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_SUCCESS; }
int MPI_Ibcast(void *buffer, int count, MPI_Datatype datatype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_SUCCESS; }
int MPI_Ibcast_c(void *buffer, MPI_Count count, MPI_Datatype datatype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_SUCCESS; }
int MPI_Ibsend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Isend(buf,count,datatype,dest,tag,comm,request); }
int MPI_Ibsend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Isend_c(buf,count,datatype,dest,tag,comm,request); }
int MPI_Iexscan(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_SUCCESS; }
int MPI_Iexscan_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_SUCCESS; }

int MPI_Igather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Gather(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,root,comm); }
int MPI_Igather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Gather_c(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,root,comm); }
int MPI_Igatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Gatherv(sendbuf,sendcount,sendtype,recvbuf,recvcounts,displs,recvtype,root,comm); }
int MPI_Igatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Gatherv_c(sendbuf,sendcount,sendtype,recvbuf,recvcounts,displs,recvtype,root,comm); }

int MPI_Improbe(int source, int tag, MPI_Comm comm, int *flag, MPI_Message *message, MPI_Status *status) {
    int err = p2p_check(comm, 0, source, tag, 1);
    if (err != MPI_SUCCESS) return err;
    if (!flag || !message) return MPI_ERR_ARG;
    if (source == MPI_PROC_NULL) {
        *flag = 1;
        *message = MPI_MESSAGE_NO_PROC;
        set_status(status, MPI_PROC_NULL, MPI_ANY_TAG, 0, 0);
        return MPI_SUCCESS;
    }
    *flag = 0;
    *message = MPI_MESSAGE_NULL;
    if (!p2p_find_unexpected(comm, tag, 0)) return MPI_SUCCESS;
    int i = 0;
    while (i < num_matched && matched_msgs[i]) i++;
    if (i == num_matched) {
        if (grow_array((void **)&matched_msgs, &matched_cap, num_matched + 1, sizeof(*matched_msgs)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
        num_matched++;
    }
    struct p2p_msg *m = p2p_find_unexpected(comm, tag, 1);
    matched_msgs[i] = m;
    *flag = 1;
    *message = (MPI_Message)(intptr_t)(MESSAGE_OFFSET + i);
    set_status(status, 0, m->tag, m->bytes, 0);
    return MPI_SUCCESS;
}
int MPI_Imrecv(void *buf, int count, MPI_Datatype datatype, MPI_Message *message, MPI_Request *request) { return MPI_Imrecv_c(buf, count, datatype, message, request); }
int MPI_Imrecv_c(void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Message *message, MPI_Request *request) {
    if (!message || !request) return MPI_ERR_ARG;
    if (count < 0) return MPI_ERR_COUNT;
    if (!type_get(datatype)) return MPI_ERR_TYPE;
    int i = (int)(intptr_t)*message - MESSAGE_OFFSET;
    int no_proc = *message == MPI_MESSAGE_NO_PROC;
    if (!no_proc && (i < 0 || i >= num_matched || !matched_msgs[i])) return MPI_ERR_REQUEST;
    int r = p2p_recv_alloc(buf, count, datatype, MPI_ANY_TAG, MPI_COMM_NULL, request);
    if (r < 0) return MPI_ERR_NO_MEM;
    if (no_proc) {
        p2p_complete_proc_null(r);
    } else {
        struct p2p_msg *m = matched_msgs[i];
        matched_msgs[i] = NULL;
        p2p_deliver(m, r);
    }
    *message = MPI_MESSAGE_NULL;
    return MPI_SUCCESS;
}

int MPI_Ineighbor_allgather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_allgather(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,comm); }
int MPI_Ineighbor_allgather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_allgather_c(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,comm); }
int MPI_Ineighbor_allgatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_allgatherv(sendbuf,sendcount,sendtype,recvbuf,recvcounts,displs,recvtype,comm); }
int MPI_Ineighbor_allgatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_allgatherv_c(sendbuf,sendcount,sendtype,recvbuf,recvcounts,displs,recvtype,comm); }
int MPI_Ineighbor_alltoall(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_alltoall(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,comm); }
int MPI_Ineighbor_alltoall_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_alltoall_c(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,comm); }
int MPI_Ineighbor_alltoallv(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_alltoallv(sendbuf,sendcounts,sdispls,sendtype,recvbuf,recvcounts,rdispls,recvtype,comm); }
int MPI_Ineighbor_alltoallv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_alltoallv_c(sendbuf,sendcounts,sdispls,sendtype,recvbuf,recvcounts,rdispls,recvtype,comm); }
int MPI_Ineighbor_alltoallw(const void *sendbuf, const int sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_alltoallw(sendbuf,sendcounts,sdispls,sendtypes,recvbuf,recvcounts,rdispls,recvtypes,comm); }
int MPI_Ineighbor_alltoallw_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Neighbor_alltoallw_c(sendbuf,sendcounts,sdispls,sendtypes,recvbuf,recvcounts,rdispls,recvtypes,comm); }

int MPI_Info_create(MPI_Info *info) {
    if (!info) return MPI_ERR_ARG;
    return info_new(info, 0, NULL, NULL);
}
int MPI_Info_create_env(int argc, char *argv[], MPI_Info *info) {
    if (!info) return MPI_ERR_ARG;
    MPI_Info env;
    int err = info_new(&env, 0, NULL, NULL);
    if (err != MPI_SUCCESS) return err;
    err = info_fill_env(info_lookup(env), argc, argv);
    if (err != MPI_SUCCESS) { MPI_Info_free(&env); return err; }
    *info = env;
    return MPI_SUCCESS;
}
int MPI_Info_delete(MPI_Info info, const char *key) {
    struct info_obj *o = info_lookup(info);
    if (!o) return MPI_ERR_INFO;
    int err = info_check_key(key);
    if (err != MPI_SUCCESS) return err;
    int i = info_find(o, key);
    if (i < 0) return MPI_ERR_INFO_NOKEY;
    free(o->pairs[i].key);
    free(o->pairs[i].value);
    /* Keep the order of the other keys. */
    memmove(&o->pairs[i], &o->pairs[i + 1], (size_t)(o->npairs - i - 1) * sizeof(o->pairs[0]));
    o->npairs--;
    return MPI_SUCCESS;
}
int MPI_Info_dup(MPI_Info info, MPI_Info *newinfo) {
    const struct info_obj *o = info_lookup(info);
    if (!o) return MPI_ERR_INFO;
    if (!newinfo) return MPI_ERR_ARG;
    MPI_Info dup;
    int err = info_new(&dup, 0, NULL, NULL);
    if (err != MPI_SUCCESS) return err;
    /* info_new may move info_objs, but not the objects it points to, so o stays valid. */
    struct info_obj *d = info_lookup(dup);
    for (int i = 0; i < o->npairs && err == MPI_SUCCESS; i++)
        err = info_put(d, o->pairs[i].key, o->pairs[i].value);
    if (err != MPI_SUCCESS) { MPI_Info_free(&dup); return err; }
    *newinfo = dup;
    return MPI_SUCCESS;
}
int MPI_Info_free(MPI_Info *info) {
    if (!info) return MPI_ERR_ARG;
    /* MPI_INFO_ENV is predefined, so it cannot be freed. */
    intptr_t i = (intptr_t)*info - HANDLE_OFFSET;
    if (i < 0 || i >= info_slots || !info_objs[i]) return MPI_ERR_INFO;
    info_clear(info_objs[i]);
    free(info_objs[i]);
    info_objs[i] = NULL;
    *info = MPI_INFO_NULL;
    return MPI_SUCCESS;
}
/* Deprecated since MPI-4.0. In C, value holds valuelen characters plus the null terminator. */
int MPI_Info_get(MPI_Info info, const char *key, int valuelen, char *value, int *flag) {
    const struct info_obj *o = info_lookup(info);
    if (!o) return MPI_ERR_INFO;
    int err = info_check_key(key);
    if (err != MPI_SUCCESS) return err;
    if (!flag || !value || valuelen < 0) return MPI_ERR_ARG;
    int i = info_find(o, key);
    *flag = i >= 0;
    if (i >= 0) {
        size_t n = strlen(o->pairs[i].value);
        if (n > (size_t)valuelen) n = (size_t)valuelen;
        memcpy(value, o->pairs[i].value, n);
        value[n] = '\0';
    }
    return MPI_SUCCESS;
}
int MPI_Info_get_nkeys(MPI_Info info, int *nkeys) {
    const struct info_obj *o = info_lookup(info);
    if (!o) return MPI_ERR_INFO;
    if (!nkeys) return MPI_ERR_ARG;
    *nkeys = o->npairs;
    return MPI_SUCCESS;
}
int MPI_Info_get_nthkey(MPI_Info info, int n, char *key) {
    const struct info_obj *o = info_lookup(info);
    if (!o) return MPI_ERR_INFO;
    if (!key || n < 0 || n >= o->npairs) return MPI_ERR_ARG;
    strcpy(key, o->pairs[n].key);
    return MPI_SUCCESS;
}
/* On input, *buflen is the size of value, including the null terminator. On output, it is
 * the size needed. A value that does not fit is truncated, and with *buflen = 0, value is
 * not touched (MPI-5.0 Chapter 10). */
int MPI_Info_get_string(MPI_Info info, const char *key, int *buflen, char *value, int *flag) {
    const struct info_obj *o = info_lookup(info);
    if (!o) return MPI_ERR_INFO;
    int err = info_check_key(key);
    if (err != MPI_SUCCESS) return err;
    if (!buflen || !flag || *buflen < 0 || (*buflen > 0 && !value)) return MPI_ERR_ARG;
    int i = info_find(o, key);
    *flag = i >= 0;
    if (i < 0) return MPI_SUCCESS;
    size_t len = strlen(o->pairs[i].value);
    if (*buflen > 0) {
        size_t n = len < (size_t)*buflen - 1 ? len : (size_t)*buflen - 1;
        memcpy(value, o->pairs[i].value, n);
        value[n] = '\0';
    }
    *buflen = (int)len + 1;
    return MPI_SUCCESS;
}
/* Deprecated since MPI-4.0. *valuelen excludes the null terminator, and is not touched
 * when key is not set. */
int MPI_Info_get_valuelen(MPI_Info info, const char *key, int *valuelen, int *flag) {
    const struct info_obj *o = info_lookup(info);
    if (!o) return MPI_ERR_INFO;
    int err = info_check_key(key);
    if (err != MPI_SUCCESS) return err;
    if (!valuelen || !flag) return MPI_ERR_ARG;
    int i = info_find(o, key);
    *flag = i >= 0;
    if (i >= 0) *valuelen = (int)strlen(o->pairs[i].value);
    return MPI_SUCCESS;
}
int MPI_Info_set(MPI_Info info, const char *key, const char *value) {
    struct info_obj *o = info_lookup(info);
    if (!o) return MPI_ERR_INFO;
    int err = info_check_key(key);
    if (err != MPI_SUCCESS) return err;
    if (!value) return MPI_ERR_ARG;
    if (strlen(value) > MPI_MAX_INFO_VAL) return MPI_ERR_INFO_VALUE;
    return info_put(o, key, value);
}

int MPI_Init(int *argc, char ***argv) {
    mpi_is_initialized = 1;
    info_clear(&info_env);
    return info_fill_env(&info_env, argc ? *argc : 0, argv ? *argv : NULL);
}
int MPI_Init_thread(int *argc, char ***argv, int required, int *provided) {
    if (provided) *provided = MPI_STUB_THREAD_LEVEL;
    return MPI_Init(argc, argv);
}
int MPI_Initialized(int *flag) { if(flag)*flag=mpi_is_initialized; return MPI_SUCCESS; }

int MPI_Intercomm_create(MPI_Comm local_comm, int local_leader, MPI_Comm peer_comm, int remote_leader, int tag, MPI_Comm *newintercomm) {
    CHECK_COMM(local_comm);
    if (!newintercomm) return MPI_ERR_ARG;
    /* The new inter-communicator inherits the error handler of local_comm (Section 7.6.2). */
    *newintercomm = comm_new(local_comm);
    return *newintercomm == MPI_COMM_NULL ? MPI_ERR_INTERN : MPI_SUCCESS;
}
int MPI_Intercomm_create_from_groups(MPI_Group local_group, int local_leader, MPI_Group remote_group, int remote_leader, const char *stringtag, MPI_Info info, MPI_Errhandler errhandler, MPI_Comm *newintercomm) { return comm_from_group(local_group, remote_group, errhandler, newintercomm); }
int MPI_Intercomm_merge(MPI_Comm intercomm, int high, MPI_Comm *newintracomm) {
    CHECK_COMM(intercomm);
    if (!newintracomm) return MPI_ERR_ARG;
    *newintracomm = comm_new(intercomm);
    return *newintracomm == MPI_COMM_NULL ? MPI_ERR_INTERN : MPI_SUCCESS;
}

int MPI_Iprobe(int source, int tag, MPI_Comm comm, int *flag, MPI_Status *status) {
    int err = p2p_check(comm, 0, source, tag, 1);
    if (err != MPI_SUCCESS) return err;
    if (!flag) return MPI_ERR_ARG;
    if (source == MPI_PROC_NULL) { *flag = 1; set_status(status, MPI_PROC_NULL, MPI_ANY_TAG, 0, 0); return MPI_SUCCESS; }
    const struct p2p_msg *m = p2p_find_unexpected(comm, tag, 0);
    *flag = m != NULL;
    if (m) set_status(status, 0, m->tag, m->bytes, 0);
    return MPI_SUCCESS;
}

int MPI_Irecv(void *buf, int count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Irecv_c(buf, count, datatype, source, tag, comm, request); }
int MPI_Irecv_c(void *buf, MPI_Count count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request) {
    return request ? p2p_recv(buf, count, datatype, source, tag, comm, request) : MPI_ERR_ARG;
}

int MPI_Ireduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Reduce(sendbuf,recvbuf,count,datatype,op,root,comm); }
int MPI_Ireduce_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Reduce_c(sendbuf,recvbuf,count,datatype,op,root,comm); }
int MPI_Ireduce_scatter(const void *sendbuf, void *recvbuf, const int recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Reduce_scatter(sendbuf,recvbuf,recvcounts,datatype,op,comm); }
int MPI_Ireduce_scatter_c(const void *sendbuf, void *recvbuf, const MPI_Count recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Reduce_scatter_c(sendbuf,recvbuf,recvcounts,datatype,op,comm); }
int MPI_Ireduce_scatter_block(const void *sendbuf, void *recvbuf, int recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Reduce_scatter_block(sendbuf,recvbuf,recvcount,datatype,op,comm); }
int MPI_Ireduce_scatter_block_c(const void *sendbuf, void *recvbuf, MPI_Count recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Reduce_scatter_block_c(sendbuf,recvbuf,recvcount,datatype,op,comm); }

int MPI_Irsend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Isend(buf, count, datatype, dest, tag, comm, request); }
int MPI_Irsend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Isend_c(buf, count, datatype, dest, tag, comm, request); }
int MPI_Is_thread_main(int *flag) { if(flag)*flag=1; return MPI_SUCCESS; }
int MPI_Iscan(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Scan(sendbuf,recvbuf,count,datatype,op,comm); }
int MPI_Iscan_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Scan_c(sendbuf,recvbuf,count,datatype,op,comm); }
int MPI_Iscatter(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Scatter(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,root,comm); }
int MPI_Iscatter_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Scatter_c(sendbuf,sendcount,sendtype,recvbuf,recvcount,recvtype,root,comm); }
int MPI_Iscatterv(const void *sendbuf, const int sendcounts[], const int displs[], MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Scatterv(sendbuf,sendcounts,displs,sendtype,recvbuf,recvcount,recvtype,root,comm); }
int MPI_Iscatterv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint displs[], MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { CHECK_ROOT(root); if(request)*request=(MPI_Request)(intptr_t)DUMMY_REQUEST_ID; return MPI_Scatterv_c(sendbuf,sendcounts,displs,sendtype,recvbuf,recvcount,recvtype,root,comm); }

int MPI_Isend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Isend_c(buf, count, datatype, dest, tag, comm, request); }
int MPI_Isend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) {
    return request ? p2p_send(buf, count, datatype, dest, tag, comm, 0, request) : MPI_ERR_ARG;
}
int MPI_Isendrecv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, int dest, int sendtag, void *recvbuf, int recvcount, MPI_Datatype recvtype, int source, int recvtag, MPI_Comm comm, MPI_Request *request) { return MPI_Isendrecv_c(sendbuf, sendcount, sendtype, dest, sendtag, recvbuf, recvcount, recvtype, source, recvtag, comm, request); }
int MPI_Isendrecv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, int dest, int sendtag, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int source, int recvtag, MPI_Comm comm, MPI_Request *request) {
    if (!request) return MPI_ERR_ARG;
    int err = p2p_check(comm, recvcount, source, recvtag, 1);
    if (err != MPI_SUCCESS) return err;
    /* The send copies its data first, so the receive may use the same memory. The send of
     * a standard send is complete at once, and the request of the receive stands for both. */
    MPI_Request sreq;
    if ((err = MPI_Isend_c(sendbuf, sendcount, sendtype, dest, sendtag, comm, &sreq)) != MPI_SUCCESS) return err;
    MPI_Request_free(&sreq);
    return MPI_Irecv_c(recvbuf, recvcount, recvtype, source, recvtag, comm, request);
}
int MPI_Isendrecv_replace(void *buf, int count, MPI_Datatype datatype, int dest, int sendtag, int source, int recvtag, MPI_Comm comm, MPI_Request *request) { return MPI_Isendrecv_replace_c(buf, count, datatype, dest, sendtag, source, recvtag, comm, request); }
int MPI_Isendrecv_replace_c(void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int sendtag, int source, int recvtag, MPI_Comm comm, MPI_Request *request) { return MPI_Isendrecv_c(buf, count, datatype, dest, sendtag, buf, count, datatype, source, recvtag, comm, request); }
int MPI_Issend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Issend_c(buf, count, datatype, dest, tag, comm, request); }
int MPI_Issend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) {
    return request ? p2p_send(buf, count, datatype, dest, tag, comm, 1, request) : MPI_ERR_ARG;
}

int MPI_Keyval_create(MPI_Copy_function *copy_fn, MPI_Delete_function *delete_fn, int *keyval, void *extra_state) { return MPI_Comm_create_keyval(copy_fn, delete_fn, keyval, extra_state); }
int MPI_Keyval_free(int *keyval) { return MPI_Comm_free_keyval(keyval); }
int MPI_Lookup_name(const char *service_name, MPI_Info info, char *port_name) { return MPI_SUCCESS; }
int MPI_Mprobe(int source, int tag, MPI_Comm comm, MPI_Message *message, MPI_Status *status) {
    int flag = 0;
    int err = MPI_Improbe(source, tag, comm, &flag, message, status);
    return err != MPI_SUCCESS ? err : flag ? MPI_SUCCESS : ERR_DEADLOCK;
}
int MPI_Mrecv(void *buf, int count, MPI_Datatype datatype, MPI_Message *message, MPI_Status *status) { return MPI_Mrecv_c(buf, count, datatype, message, status); }
int MPI_Mrecv_c(void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Message *message, MPI_Status *status) {
    MPI_Request req;
    int err = MPI_Imrecv_c(buf, count, datatype, message, &req);
    return err != MPI_SUCCESS ? err : MPI_Wait(&req, status);
}


static MPI_Count nbr_count(const struct nbr_side *s, int i) {
    return s->counts_c ? s->counts_c[i] : s->counts_i ? s->counts_i[i] : s->count;
}

static MPI_Datatype nbr_type(const struct nbr_side *s, int i) { return s->types ? s->types[i] : s->type; }

static MPI_Aint nbr_offset(const struct nbr_side *s, int i) {
    if (s->same_block) return 0;
    if (s->types) return s->displs_c[i];
    MPI_Aint extent = get_type_extent(s->type);
    if (s->displs_c) return s->displs_c[i] * extent;
    if (s->displs_i) return (MPI_Aint)s->displs_i[i] * extent;
    return (MPI_Aint)i * (MPI_Aint)s->count * extent;
}

/* Run a neighbourhood collective on comm: copy into each receive block the send block
 * that neighbor_source_block() matches with it. A communicator without a topology gives
 * MPI_ERR_TOPOLOGY, and MPI_IN_PLACE, which neighbourhood collectives do not allow, gives
 * MPI_ERR_BUFFER. A send buffer that overlaps the receive buffer is erroneous too, but
 * typed_copy allows overlap, so the stub does not need to reject it. */
static int neighbor_exchange(MPI_Comm comm, const struct nbr_side *send, const struct nbr_side *recv) {
    const struct comm_topo *t = comm_topology(comm);
    if (!t) return MPI_ERR_TOPOLOGY;
    if (is_in_place(send->buf)) return MPI_ERR_BUFFER;
    int nin, nout;
    neighbor_counts(t, &nin, &nout);
    for (int i = 0; i < nin; i++) {
        int j = neighbor_source_block(t, i, nout);
        if (j < 0) continue;
        int err = typed_copy(BUF_AT(send->buf, nbr_offset(send, j)), nbr_count(send, j), nbr_type(send, j),
                             BUF_AT(recv->buf, nbr_offset(recv, i)), nbr_count(recv, i), nbr_type(recv, i));
        if (err != MPI_SUCCESS) return err;
    }
    return MPI_SUCCESS;
}

/* Create a persistent neighbourhood collective: MPI_Start runs neighbor_exchange with the
 * stored sides. Like the blocking call, it reads the caller's buffers and count, displacement
 * and type arrays only then, so the caller must keep them until the request is freed. */
static int neighbor_persist(MPI_Comm comm, const struct nbr_side *send, const struct nbr_side *recv, MPI_Request *request) {
    if (!request) return MPI_ERR_REQUEST;
    P_REQ_ALLOC(id, request);
    if (!r) return MPI_ERR_INTERN;
    r->coll_type = 7;
    r->comm = comm;
    r->nbr_send = *send;
    r->nbr_recv = *recv;
    persist_hold(r, send->types ? MPI_DATATYPE_NULL : send->type, recv->types ? MPI_DATATYPE_NULL : recv->type);
    /* MPI_Neighbor_alltoallw_init: one datatype per neighbour, outdegree to send and
     * indegree to receive. */
    const struct comm_topo *t = comm_topology(comm);
    int nin = 0, nout = 0;
    if (t) neighbor_counts(t, &nin, &nout);
    int n = (send->types ? nout : 0) + (recv->types ? nin : 0);
    if (n > 0) {
        r->held_list = (struct dtype **)malloc((size_t)n * sizeof(*r->held_list));
        if (!r->held_list) { MPI_Request_free(request); return MPI_ERR_NO_MEM; }
        for (int k = 0; k < n; k++) {
            struct dtype *d = type_get(k < (send->types ? nout : 0) ? send->types[k] : recv->types[k - (send->types ? nout : 0)]);
            if (d) type_ref(d);
            r->held_list[r->nheld++] = d;
        }
    }
    return MPI_SUCCESS;
}

int MPI_Neighbor_allgather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_allgather_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int MPI_Neighbor_allgather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm) {
    struct nbr_side send = {.buf = sendbuf, .count = sendcount, .type = sendtype}, recv = {.buf = recvbuf, .count = recvcount, .type = recvtype};
    send.same_block = 1;
    return neighbor_exchange(comm, &send, &recv);
}
int MPI_Neighbor_allgather_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_allgather_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }
int MPI_Neighbor_allgather_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) {
    struct nbr_side send = {.buf = sendbuf, .count = sendcount, .type = sendtype, .same_block = 1}, recv = {.buf = recvbuf, .count = recvcount, .type = recvtype};
    return neighbor_persist(comm, &send, &recv, request);
}

int MPI_Neighbor_allgatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm) {
    struct nbr_side send = {.buf = sendbuf, .count = sendcount, .type = sendtype}, recv = {.buf = recvbuf, .count = 0, .type = recvtype};
    send.same_block = 1;
    recv.counts_i = recvcounts; recv.displs_i = displs;
    return neighbor_exchange(comm, &send, &recv);
}
int MPI_Neighbor_allgatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm) {
    struct nbr_side send = {.buf = sendbuf, .count = sendcount, .type = sendtype}, recv = {.buf = recvbuf, .count = 0, .type = recvtype};
    send.same_block = 1;
    recv.counts_c = recvcounts; recv.displs_c = displs;
    return neighbor_exchange(comm, &send, &recv);
}
int MPI_Neighbor_allgatherv_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) {
    struct nbr_side send = {.buf = sendbuf, .count = sendcount, .type = sendtype, .same_block = 1}, recv = {.buf = recvbuf, .type = recvtype, .counts_i = recvcounts, .displs_i = displs};
    return neighbor_persist(comm, &send, &recv, request);
}
int MPI_Neighbor_allgatherv_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) {
    struct nbr_side send = {.buf = sendbuf, .count = sendcount, .type = sendtype, .same_block = 1}, recv = {.buf = recvbuf, .type = recvtype, .counts_c = recvcounts, .displs_c = displs};
    return neighbor_persist(comm, &send, &recv, request);
}

int MPI_Neighbor_alltoall(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_alltoall_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int MPI_Neighbor_alltoall_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm) {
    struct nbr_side send = {.buf = sendbuf, .count = sendcount, .type = sendtype}, recv = {.buf = recvbuf, .count = recvcount, .type = recvtype};
    return neighbor_exchange(comm, &send, &recv);
}
int MPI_Neighbor_alltoall_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_alltoall_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }
int MPI_Neighbor_alltoall_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) {
    struct nbr_side send = {.buf = sendbuf, .count = sendcount, .type = sendtype}, recv = {.buf = recvbuf, .count = recvcount, .type = recvtype};
    return neighbor_persist(comm, &send, &recv, request);
}

int MPI_Neighbor_alltoallv(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm) {
    struct nbr_side send = {.buf = sendbuf, .count = 0, .type = sendtype}, recv = {.buf = recvbuf, .count = 0, .type = recvtype};
    send.counts_i = sendcounts; send.displs_i = sdispls;
    recv.counts_i = recvcounts; recv.displs_i = rdispls;
    return neighbor_exchange(comm, &send, &recv);
}
int MPI_Neighbor_alltoallv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm) {
    struct nbr_side send = {.buf = sendbuf, .count = 0, .type = sendtype}, recv = {.buf = recvbuf, .count = 0, .type = recvtype};
    send.counts_c = sendcounts; send.displs_c = sdispls;
    recv.counts_c = recvcounts; recv.displs_c = rdispls;
    return neighbor_exchange(comm, &send, &recv);
}
int MPI_Neighbor_alltoallv_init(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) {
    struct nbr_side send = {.buf = sendbuf, .type = sendtype, .counts_i = sendcounts, .displs_i = sdispls}, recv = {.buf = recvbuf, .type = recvtype, .counts_i = recvcounts, .displs_i = rdispls};
    return neighbor_persist(comm, &send, &recv, request);
}
int MPI_Neighbor_alltoallv_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) {
    struct nbr_side send = {.buf = sendbuf, .type = sendtype, .counts_c = sendcounts, .displs_c = sdispls}, recv = {.buf = recvbuf, .type = recvtype, .counts_c = recvcounts, .displs_c = rdispls};
    return neighbor_persist(comm, &send, &recv, request);
}

int MPI_Neighbor_alltoallw(const void *sendbuf, const int sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm) {
    struct nbr_side send = {.buf = sendbuf, .count = 0, .type = MPI_BYTE}, recv = {.buf = recvbuf, .count = 0, .type = MPI_BYTE};
    send.counts_i = sendcounts; send.displs_c = sdispls; send.types = sendtypes;
    recv.counts_i = recvcounts; recv.displs_c = rdispls; recv.types = recvtypes;
    return neighbor_exchange(comm, &send, &recv);
}
int MPI_Neighbor_alltoallw_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm) {
    struct nbr_side send = {.buf = sendbuf, .count = 0, .type = MPI_BYTE}, recv = {.buf = recvbuf, .count = 0, .type = MPI_BYTE};
    send.counts_c = sendcounts; send.displs_c = sdispls; send.types = sendtypes;
    recv.counts_c = recvcounts; recv.displs_c = rdispls; recv.types = recvtypes;
    return neighbor_exchange(comm, &send, &recv);
}
int MPI_Neighbor_alltoallw_init(const void *sendbuf, const int sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Info info, MPI_Request *request) {
    struct nbr_side send = {.buf = sendbuf, .type = MPI_BYTE, .counts_i = sendcounts, .displs_c = sdispls, .types = sendtypes}, recv = {.buf = recvbuf, .type = MPI_BYTE, .counts_i = recvcounts, .displs_c = rdispls, .types = recvtypes};
    return neighbor_persist(comm, &send, &recv, request);
}
int MPI_Neighbor_alltoallw_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Info info, MPI_Request *request) {
    struct nbr_side send = {.buf = sendbuf, .type = MPI_BYTE, .counts_c = sendcounts, .displs_c = sdispls, .types = sendtypes}, recv = {.buf = recvbuf, .type = MPI_BYTE, .counts_c = recvcounts, .displs_c = rdispls, .types = recvtypes};
    return neighbor_persist(comm, &send, &recv, request);
}

int MPI_Op_commutative(MPI_Op op, int *commute) {
    if (!commute) return MPI_ERR_ARG;
    struct user_op *u = user_op_get(op);
    if (!u && !op_is_predefined(op)) return MPI_ERR_OP;
    *commute = u ? u->commute : 1;
    return MPI_SUCCESS;
}
static int op_create(MPI_User_function *fn, MPI_User_function_c *fn_c, int commute, MPI_Op *op) {
    if (!op || (!fn && !fn_c)) return MPI_ERR_ARG;
    int i = 0;
    while (i < num_user_ops && user_ops[i].live) i++;
    if (i == num_user_ops) {
        if (grow_array((void **)&user_ops, &user_ops_cap, num_user_ops + 1, sizeof(*user_ops)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
        num_user_ops++;
    }
    user_ops[i] = (struct user_op){ 1, commute != 0, fn, fn_c };
    *op = (MPI_Op)(intptr_t)(OP_OFFSET + i);
    return MPI_SUCCESS;
}
int MPI_Op_create(MPI_User_function *user_fn, int commute, MPI_Op *op) { return op_create(user_fn, NULL, commute, op); }
int MPI_Op_create_c(MPI_User_function_c *user_fn, int commute, MPI_Op *op) { return op_create(NULL, user_fn, commute, op); }
int MPI_Op_free(MPI_Op *op) {
    if (!op) return MPI_ERR_ARG;
    /* MPI_Op_free frees only user-defined operations (Section 6.9.5). */
    struct user_op *u = user_op_get(*op);
    if (!u) return MPI_ERR_OP;
    u->live = 0;
    *op = MPI_OP_NULL;
    return MPI_SUCCESS;
}
int MPI_Open_port(MPI_Info info, char *port_name) { return MPI_SUCCESS; }

/* Pack or unpack count copies of datatype at buf, at *position of packed, which holds
 * size bytes. With external set, the packed data are in "external32". */
static int pack_impl(int to_packed, int external, void *buf, MPI_Count count, MPI_Datatype datatype, void *packed, MPI_Count size, MPI_Count *position) {
    struct dtype *t = type_get(datatype);
    if (!t) return MPI_ERR_TYPE;
    if (count < 0) return MPI_ERR_COUNT;
    if (!position || *position < 0) return MPI_ERR_ARG;
    MPI_Count bytes = count * (external ? t->ext_size : t->size);
    if (bytes > size - *position) return MPI_ERR_TRUNCATE;
    if (bytes == 0) return MPI_SUCCESS;
    if (!packed) return MPI_ERR_BUFFER;
    char *at = (char *)packed + *position;
    if (external) {
        struct walk w = { external_run, 1, to_packed, at, 0, bytes, MPI_SUCCESS };
        walk_copies(&w, t, (intptr_t)buf, count);
        if (w.err != MPI_SUCCESS) return w.err;
    } else if (to_packed) {
        type_pack(buf, count, t, at, bytes);
    } else {
        type_unpack(at, bytes, buf, count, t);
    }
    *position += bytes;
    return MPI_SUCCESS;
}
/* MPI_Pack and MPI_Unpack, with int sizes. */
static int pack_int(int to_packed, void *buf, int count, MPI_Datatype datatype, void *packed, int size, int *position, MPI_Comm comm) {
    CHECK_COMM(comm);
    if (!position) return MPI_ERR_ARG;
    MPI_Count pos = *position;
    int err = pack_impl(to_packed, 0, buf, count, datatype, packed, size, &pos);
    if (err == MPI_SUCCESS) *position = (int)pos;
    return err;
}
static int pack_external_aint(int to_packed, const char *datarep, void *buf, MPI_Count count, MPI_Datatype datatype, void *packed, MPI_Aint size, MPI_Aint *position) {
    if (!datarep || strcmp(datarep, "external32") != 0) return MPI_ERR_ARG;
    if (!position) return MPI_ERR_ARG;
    MPI_Count pos = *position;
    int err = pack_impl(to_packed, 1, buf, count, datatype, packed, size, &pos);
    if (err == MPI_SUCCESS) *position = (MPI_Aint)pos;
    return err;
}
static int pack_size_impl(int external, MPI_Count incount, MPI_Datatype datatype, MPI_Count *size) {
    struct dtype *t = type_get(datatype);
    if (!t) return MPI_ERR_TYPE;
    if (incount < 0) return MPI_ERR_COUNT;
    if (!size) return MPI_ERR_ARG;
    *size = incount * (external ? t->ext_size : t->size);
    return MPI_SUCCESS;
}
int MPI_Pack(const void *inbuf, int incount, MPI_Datatype datatype, void *outbuf, int outsize, int *position, MPI_Comm comm) {
    return pack_int(1, (void *)(uintptr_t)inbuf, incount, datatype, outbuf, outsize, position, comm);
}
int MPI_Pack_c(const void *inbuf, MPI_Count incount, MPI_Datatype datatype, void *outbuf, MPI_Count outsize, MPI_Count *position, MPI_Comm comm) {
    CHECK_COMM(comm);
    return pack_impl(1, 0, (void *)(uintptr_t)inbuf, incount, datatype, outbuf, outsize, position);
}
int MPI_Pack_external(const char *datarep, const void *inbuf, int incount, MPI_Datatype datatype, void *outbuf, MPI_Aint outsize, MPI_Aint *position) {
    return pack_external_aint(1, datarep, (void *)(uintptr_t)inbuf, incount, datatype, outbuf, outsize, position);
}
int MPI_Pack_external_c(const char *datarep, const void *inbuf, MPI_Count incount, MPI_Datatype datatype, void *outbuf, MPI_Count outsize, MPI_Count *position) {
    if (!datarep || strcmp(datarep, "external32") != 0) return MPI_ERR_ARG;
    return pack_impl(1, 1, (void *)(uintptr_t)inbuf, incount, datatype, outbuf, outsize, position);
}
int MPI_Pack_external_size(const char *datarep, int incount, MPI_Datatype datatype, MPI_Aint *size) {
    MPI_Count n = 0;
    if (!datarep || strcmp(datarep, "external32") != 0 || !size) return MPI_ERR_ARG;
    int err = pack_size_impl(1, incount, datatype, &n);
    if (err == MPI_SUCCESS) *size = (MPI_Aint)n;
    return err;
}
int MPI_Pack_external_size_c(const char *datarep, MPI_Count incount, MPI_Datatype datatype, MPI_Count *size) {
    if (!datarep || strcmp(datarep, "external32") != 0) return MPI_ERR_ARG;
    return pack_size_impl(1, incount, datatype, size);
}
int MPI_Pack_size(int incount, MPI_Datatype datatype, MPI_Comm comm, int *size) {
    MPI_Count n = 0;
    CHECK_COMM(comm);
    if (!size) return MPI_ERR_ARG;
    int err = pack_size_impl(0, incount, datatype, &n);
    if (err == MPI_SUCCESS && n > INT_MAX) err = MPI_ERR_VALUE_TOO_LARGE;
    if (err == MPI_SUCCESS) *size = (int)n;
    return err;
}
int MPI_Pack_size_c(MPI_Count incount, MPI_Datatype datatype, MPI_Comm comm, MPI_Count *size) {
    CHECK_COMM(comm);
    return pack_size_impl(0, incount, datatype, size);
}

int MPI_Parrived(MPI_Request request, int partition, int *flag) {
    if (!flag) return MPI_ERR_ARG;
    /* A null or inactive request gives true (Section 4.2.2). */
    if (request == MPI_REQUEST_NULL) { *flag = 1; return MPI_SUCCESS; }
    PersistReq *r = persist_of(request);
    if (!r || !r->active || r->coll_type != 104) return MPI_ERR_REQUEST;
    if (partition < 0 || partition >= r->partitions) return MPI_ERR_ARG;
    *flag = !r->started || r->marks[partition];
    return MPI_SUCCESS;
}
int MPI_Pcontrol(const int level, ...) { return MPI_SUCCESS; }
int MPI_Pready(int partition, MPI_Request request) { return part_ready(request, 1, NULL, partition); }
int MPI_Pready_list(int length, const int array_of_partitions[], MPI_Request request) { if (length > 0 && !array_of_partitions) return MPI_ERR_ARG; return part_ready(request, length, array_of_partitions, 0); }
int MPI_Pready_range(int partition_low, int partition_high, MPI_Request request) { return part_ready(request, partition_high >= partition_low ? partition_high - partition_low + 1 : 0, NULL, partition_low); }
int MPI_Precv_init(void *buf, int partitions, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return part_init(1, buf, partitions, count, datatype, dest, tag, comm, request); }
int MPI_Precv_init_c(void *buf, int partitions, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return part_init(1, buf, partitions, count, datatype, dest, tag, comm, request); }
int MPI_Probe(int source, int tag, MPI_Comm comm, MPI_Status *status) {
    int flag = 0;
    int err = MPI_Iprobe(source, tag, comm, &flag, status);
    return err != MPI_SUCCESS ? err : flag ? MPI_SUCCESS : ERR_DEADLOCK;
}
int MPI_Psend_init(const void *buf, int partitions, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return part_init(0, buf, partitions, count, datatype, dest, tag, comm, request); }
int MPI_Psend_init_c(const void *buf, int partitions, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return part_init(0, buf, partitions, count, datatype, dest, tag, comm, request); }
int MPI_Publish_name(const char *service_name, MPI_Info info, const char *port_name) { return MPI_SUCCESS; }
int MPI_Put(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Win win) { return rma_put(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win); }
int MPI_Put_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Win win) { return rma_put(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win); }
int MPI_Query_thread(int *provided) { if(provided)*provided=MPI_STUB_THREAD_LEVEL; return MPI_SUCCESS; }
int MPI_Raccumulate(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win, MPI_Request *request) { return rma_request(request ? rma_accumulate(origin_addr, origin_count, origin_datatype, NULL, 0, MPI_DATATYPE_NULL, target_rank, target_disp, target_count, target_datatype, op, win) : MPI_ERR_ARG, request); }
int MPI_Raccumulate_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win, MPI_Request *request) { return rma_request(request ? rma_accumulate(origin_addr, origin_count, origin_datatype, NULL, 0, MPI_DATATYPE_NULL, target_rank, target_disp, target_count, target_datatype, op, win) : MPI_ERR_ARG, request); }

int MPI_Recv(void *buf, int count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Status *status) { return MPI_Recv_c(buf, count, datatype, source, tag, comm, status); }
int MPI_Recv_c(void *buf, MPI_Count count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Status *status) {
    MPI_Request req;
    int err = MPI_Irecv_c(buf, count, datatype, source, tag, comm, &req);
    if (err != MPI_SUCCESS) return err;
    /* Without a message, the receive could never complete. */
    if (request_state(req) == REQ_PENDING) { MPI_Cancel(&req); MPI_Request_free(&req); return ERR_DEADLOCK; }
    return MPI_Wait(&req, status);
}
int MPI_Recv_init(void *buf, int count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Recv_init_c(buf, count, datatype, source, tag, comm, request); }
int MPI_Recv_init_c(void *buf, MPI_Count count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request) {
    int err = p2p_check(comm, count, source, tag, 1);
    if (err != MPI_SUCCESS) return err;
    if (!type_get(datatype)) return MPI_ERR_TYPE;
    P_REQ_ALLOC(id, request);
    if (!r) return MPI_ERR_NO_MEM;
    r->coll_type = 102; r->recvbuf = buf; r->recvcount = count; r->recvtype = datatype; r->root = source; r->tag = tag; r->comm = comm;
    r->p2p_req = MPI_REQUEST_NULL;
    persist_hold(r, datatype, MPI_DATATYPE_NULL);
    return MPI_SUCCESS;
}

int MPI_Reduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm) { CHECK_ROOT(root); return is_in_place(sendbuf) ? MPI_SUCCESS : typed_copy(sendbuf, count, datatype, recvbuf, count, datatype); }
int MPI_Reduce_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm) { CHECK_ROOT(root); return is_in_place(sendbuf) ? MPI_SUCCESS : typed_copy(sendbuf, count, datatype, recvbuf, count, datatype); }
int MPI_Reduce_init(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_REDUCE, sendbuf, count, 0, datatype, recvbuf, count, 0, datatype, op, root, comm, request); }
int MPI_Reduce_init_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_REDUCE, sendbuf, count, 0, datatype, recvbuf, count, 0, datatype, op, root, comm, request); }
int MPI_Reduce_local(const void *inbuf, void *inoutbuf, int count, MPI_Datatype datatype, MPI_Op op) {
    if (count < 0) return MPI_ERR_COUNT;
    if (!type_get(datatype)) return MPI_ERR_TYPE;
    struct user_op *u = user_op_get(op);
    if (u) {
        /* A user function gets the count in the form it was made for (Section 6.9.5). */
        if (u->fn_c) { MPI_Count n = count; u->fn_c((void *)(uintptr_t)inbuf, inoutbuf, &n, &datatype); }
        else if (count > INT_MAX) return MPI_ERR_VALUE_TOO_LARGE;
        else { int n = (int)count; u->fn((void *)(uintptr_t)inbuf, inoutbuf, &n, &datatype); }
        return MPI_SUCCESS;
    }
    /* MPI_REPLACE and MPI_NO_OP are only for one-sided accumulation. */
    if (op == MPI_REPLACE || op == MPI_NO_OP) return MPI_ERR_OP;
    return accumulate_local(inbuf, count, datatype, NULL, 0, MPI_DATATYPE_NULL, inoutbuf, count, datatype, op);
}
int MPI_Reduce_local_c(const void *inbuf, void *inoutbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op) {
    if (count < 0) return MPI_ERR_COUNT;
    if (!type_get(datatype)) return MPI_ERR_TYPE;
    struct user_op *u = user_op_get(op);
    if (u) {
        /* A user function gets the count in the form it was made for (Section 6.9.5). */
        if (u->fn_c) { MPI_Count n = count; u->fn_c((void *)(uintptr_t)inbuf, inoutbuf, &n, &datatype); }
        else if (count > INT_MAX) return MPI_ERR_VALUE_TOO_LARGE;
        else { int n = (int)count; u->fn((void *)(uintptr_t)inbuf, inoutbuf, &n, &datatype); }
        return MPI_SUCCESS;
    }
    /* MPI_REPLACE and MPI_NO_OP are only for one-sided accumulation. */
    if (op == MPI_REPLACE || op == MPI_NO_OP) return MPI_ERR_OP;
    return accumulate_local(inbuf, count, datatype, NULL, 0, MPI_DATATYPE_NULL, inoutbuf, count, datatype, op);
}
int MPI_Reduce_scatter(const void *sendbuf, void *recvbuf, const int recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { if (is_in_place(sendbuf) || !recvcounts) return MPI_SUCCESS; return typed_copy(sendbuf, recvcounts[0], datatype, recvbuf, recvcounts[0], datatype); }
int MPI_Reduce_scatter_c(const void *sendbuf, void *recvbuf, const MPI_Count recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { if (is_in_place(sendbuf) || !recvcounts) return MPI_SUCCESS; return typed_copy(sendbuf, recvcounts[0], datatype, recvbuf, recvcounts[0], datatype); }
int MPI_Reduce_scatter_block(const void *sendbuf, void *recvbuf, int recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return is_in_place(sendbuf) ? MPI_SUCCESS : typed_copy(sendbuf, recvcount, datatype, recvbuf, recvcount, datatype); }
int MPI_Reduce_scatter_block_c(const void *sendbuf, void *recvbuf, MPI_Count recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return is_in_place(sendbuf) ? MPI_SUCCESS : typed_copy(sendbuf, recvcount, datatype, recvbuf, recvcount, datatype); }
int MPI_Reduce_scatter_block_init(const void *sendbuf, void *recvbuf, int recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_REDUCE_SCATTER_BLOCK, sendbuf, recvcount, 0, datatype, recvbuf, recvcount, 0, datatype, op, 0, comm, request); }
int MPI_Reduce_scatter_block_init_c(const void *sendbuf, void *recvbuf, MPI_Count recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_REDUCE_SCATTER_BLOCK, sendbuf, recvcount, 0, datatype, recvbuf, recvcount, 0, datatype, op, 0, comm, request); }
int MPI_Reduce_scatter_init(const void *sendbuf, void *recvbuf, const int recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_REDUCE_SCATTER, sendbuf, FIRST(recvcounts, 0), 0, datatype, recvbuf, FIRST(recvcounts, 0), 0, datatype, op, 0, comm, request); }
int MPI_Reduce_scatter_init_c(const void *sendbuf, void *recvbuf, const MPI_Count recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_REDUCE_SCATTER, sendbuf, FIRST(recvcounts, 0), 0, datatype, recvbuf, FIRST(recvcounts, 0), 0, datatype, op, 0, comm, request); }

int MPI_Request_free(MPI_Request *request) {
    if (!request || *request == MPI_REQUEST_NULL || greq_stale(*request)) return MPI_ERR_REQUEST;
    int gi = greq_of(*request);
    if (gi >= 0) {
        /* The free callback runs at the later of MPI_Request_free and
         * MPI_Grequest_complete (Section 13.2). */
        *request = MPI_REQUEST_NULL;
        if (greqs[gi].complete) return greq_release(gi);
        greqs[gi].freed = 1;
        return MPI_SUCCESS;
    }
    PersistReq *pr = persist_of(*request);
    if (pr) {
        if ((pr->coll_type == 101 || pr->coll_type == 102) && pr->p2p_req != MPI_REQUEST_NULL) MPI_Request_free(&pr->p2p_req);
        if (pr->coll_type == 103 || pr->coll_type == 104) {
            /* Freeing an active partitioned request is erroneous (Section 4.2.1). */
            if (pr->started) return MPI_ERR_REQUEST;
            if (pr->partner) persist_queue[pr->partner].partner = 0;
            pr->partner = 0;
            free(pr->marks); free(pr->packed);
            pr->marks = NULL; pr->packed = NULL;
        }
        type_release(pr->held[0]);
        type_release(pr->held[1]);
        pr->held[0] = pr->held[1] = NULL;
        for (int k = 0; k < pr->nheld; k++) type_release(pr->held_list[k]);
        free(pr->held_list);
        pr->held_list = NULL;
        pr->nheld = 0;
        pr->active = 0;
    } else {
        int i;
        struct p2p_req *r = p2p_lookup(*request, &i);
        /* A pending operation goes on, and its request is released when it completes. */
        if (r && r->complete) p2p_release(i);
        else if (r) r->freed = 1;
    }
    *request = MPI_REQUEST_NULL;
    return MPI_SUCCESS;
}
int MPI_Request_get_status(MPI_Request request, int *flag, MPI_Status *status) {
    if (!flag) return MPI_ERR_ARG;
    if (greq_stale(request)) return MPI_ERR_REQUEST;
    enum req_state st = request_state(request);
    *flag = st != REQ_PENDING;
    if (st == REQ_INACTIVE) set_empty_status(status);
    else if (st == REQ_DONE) return request_result(&request, status, 0);
    return MPI_SUCCESS;
}
int MPI_Request_get_status_all(int count, const MPI_Request array_of_requests[], int *flag, MPI_Status *array_of_statuses) {
    if (!flag) return MPI_ERR_ARG;
    int err = requests_check(count, array_of_requests);
    if (err != MPI_SUCCESS) return err;
    *flag = 1;
    for (int i = 0; i < count; i++) if (request_state(array_of_requests[i]) == REQ_PENDING) *flag = 0;
    if (!*flag || count == 0) return MPI_SUCCESS;
    int *errs = (int *)malloc((size_t)count * sizeof(int));
    if (!errs) return MPI_ERR_NO_MEM;
    for (int i = 0; i < count; i++) {
        int f;
        errs[i] = MPI_Request_get_status(array_of_requests[i], &f, status_at(array_of_statuses, i));
    }
    err = multiple_result(count, errs, array_of_statuses);
    free(errs);
    return err;
}
int MPI_Request_get_status_any(int count, const MPI_Request array_of_requests[], int *indx, int *flag, MPI_Status *status) {
    if (!flag || !indx) return MPI_ERR_ARG;
    int err = requests_check(count, array_of_requests);
    if (err != MPI_SUCCESS) return err;
    int active = 0;
    for (int i = 0; i < count; i++) {
        enum req_state st = request_state(array_of_requests[i]);
        if (st == REQ_INACTIVE) continue;
        active = 1;
        if (st == REQ_DONE) { *indx = i; *flag = 1; return MPI_Request_get_status(array_of_requests[i], flag, status); }
    }
    *indx = MPI_UNDEFINED;
    *flag = !active;
    if (!active) set_empty_status(status);
    return MPI_SUCCESS;
}
int MPI_Request_get_status_some(int incount, const MPI_Request array_of_requests[], int *outcount, int array_of_indices[], MPI_Status *array_of_statuses) {
    if (!outcount) return MPI_ERR_ARG;
    int err = requests_check(incount, array_of_requests);
    if (err != MPI_SUCCESS) return err;
    int *errs = (int *)malloc((size_t)(incount > 0 ? incount : 1) * sizeof(int));
    if (!errs) return MPI_ERR_NO_MEM;
    int active = 0, n = 0;
    for (int i = 0; i < incount; i++) {
        enum req_state st = request_state(array_of_requests[i]);
        if (st == REQ_INACTIVE) continue;
        active = 1;
        if (st != REQ_DONE) continue;
        int f;
        array_of_indices[n] = i;
        errs[n] = MPI_Request_get_status(array_of_requests[i], &f, status_at(array_of_statuses, n));
        n++;
    }
    *outcount = active ? n : MPI_UNDEFINED;
    err = multiple_result(n, errs, array_of_statuses);
    free(errs);
    return err;
}

int MPI_Rget(void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Win win, MPI_Request *request) { return rma_request(request ? rma_get(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win) : MPI_ERR_ARG, request); }
int MPI_Rget_accumulate(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, void *result_addr, int result_count, MPI_Datatype result_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win, MPI_Request *request) { return rma_request(request ? rma_accumulate(origin_addr, origin_count, origin_datatype, result_addr, result_count, result_datatype, target_rank, target_disp, target_count, target_datatype, op, win) : MPI_ERR_ARG, request); }
int MPI_Rget_accumulate_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, void *result_addr, MPI_Count result_count, MPI_Datatype result_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win, MPI_Request *request) { return rma_request(request ? rma_accumulate(origin_addr, origin_count, origin_datatype, result_addr, result_count, result_datatype, target_rank, target_disp, target_count, target_datatype, op, win) : MPI_ERR_ARG, request); }
int MPI_Rget_c(void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Win win, MPI_Request *request) { return rma_request(request ? rma_get(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win) : MPI_ERR_ARG, request); }
int MPI_Rput(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Win win, MPI_Request *request) { return rma_request(request ? rma_put(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win) : MPI_ERR_ARG, request); }
int MPI_Rput_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Win win, MPI_Request *request) { return rma_request(request ? rma_put(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win) : MPI_ERR_ARG, request); }
int MPI_Rsend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Send(buf,count,datatype,dest,tag,comm); }
int MPI_Rsend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Send_c(buf,count,datatype,dest,tag,comm); }
int MPI_Rsend_init(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Send_init(buf,count,datatype,dest,tag,comm,request); }
int MPI_Rsend_init_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Send_init_c(buf,count,datatype,dest,tag,comm,request); }

int MPI_Scan(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return is_in_place(sendbuf) ? MPI_SUCCESS : typed_copy(sendbuf, count, datatype, recvbuf, count, datatype); }
int MPI_Scan_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return is_in_place(sendbuf) ? MPI_SUCCESS : typed_copy(sendbuf, count, datatype, recvbuf, count, datatype); }
int MPI_Scan_init(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_SCAN, sendbuf, count, 0, datatype, recvbuf, count, 0, datatype, op, 0, comm, request); }
int MPI_Scan_init_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return coll_persist(COLL_SCAN, sendbuf, count, 0, datatype, recvbuf, count, 0, datatype, op, 0, comm, request); }

int MPI_Scatter(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { CHECK_ROOT(root); return is_in_place(recvbuf) ? MPI_SUCCESS : typed_copy(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype); }
int MPI_Scatter_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { CHECK_ROOT(root); return is_in_place(recvbuf) ? MPI_SUCCESS : typed_copy(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype); }
int MPI_Scatter_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_SCATTER, sendbuf, sendcount, 0, sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, root, comm, request); }
int MPI_Scatter_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_SCATTER, sendbuf, sendcount, 0, sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, root, comm, request); }
int MPI_Scatterv(const void *sendbuf, const int sendcounts[], const int displs[], MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { CHECK_ROOT(root); if (is_in_place(recvbuf)) return MPI_SUCCESS; return typed_copy(BUF_AT(sendbuf, (displs ? displs[0] : 0) * get_type_extent(sendtype)), sendcounts ? sendcounts[0] : 0, sendtype, recvbuf, recvcount, recvtype); }
int MPI_Scatterv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint displs[], MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { CHECK_ROOT(root); if (is_in_place(recvbuf)) return MPI_SUCCESS; return typed_copy(BUF_AT(sendbuf, (displs ? displs[0] : 0) * get_type_extent(sendtype)), sendcounts ? sendcounts[0] : 0, sendtype, recvbuf, recvcount, recvtype); }
int MPI_Scatterv_init(const void *sendbuf, const int sendcounts[], const int displs[], MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_SCATTERV, sendbuf, FIRST(sendcounts, 0), FIRST(displs, 0), sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, root, comm, request); }
int MPI_Scatterv_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint displs[], MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { CHECK_ROOT(root); return coll_persist(COLL_SCATTERV, sendbuf, FIRST(sendcounts, 0), FIRST(displs, 0), sendtype, recvbuf, recvcount, 0, recvtype, MPI_OP_NULL, root, comm, request); }

int MPI_Send(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Send_c(buf, count, datatype, dest, tag, comm); }
int MPI_Send_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) {
    MPI_Request req;
    int err = MPI_Isend_c(buf, count, datatype, dest, tag, comm, &req);
    return err != MPI_SUCCESS ? err : MPI_Wait(&req, MPI_STATUS_IGNORE);
}
int MPI_Send_init(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Send_init_c(buf, count, datatype, dest, tag, comm, request); }
int MPI_Send_init_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) {
    int err = p2p_check(comm, count, dest, tag, 0);
    if (err != MPI_SUCCESS) return err;
    if (!type_get(datatype)) return MPI_ERR_TYPE;
    P_REQ_ALLOC(id, request);
    if (!r) return MPI_ERR_NO_MEM;
    r->coll_type = 101; r->sendbuf = buf; r->sendcount = count; r->sendtype = datatype; r->root = dest; r->tag = tag; r->comm = comm;
    r->synchronous = 0; r->p2p_req = MPI_REQUEST_NULL;
    persist_hold(r, datatype, MPI_DATATYPE_NULL);
    return MPI_SUCCESS;
}
int MPI_Sendrecv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, int dest, int sendtag, void *recvbuf, int recvcount, MPI_Datatype recvtype, int source, int recvtag, MPI_Comm comm, MPI_Status *status) { return MPI_Sendrecv_c(sendbuf, sendcount, sendtype, dest, sendtag, recvbuf, recvcount, recvtype, source, recvtag, comm, status); }
int MPI_Sendrecv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, int dest, int sendtag, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int source, int recvtag, MPI_Comm comm, MPI_Status *status) {
    MPI_Request req;
    int err = MPI_Isendrecv_c(sendbuf, sendcount, sendtype, dest, sendtag, recvbuf, recvcount, recvtype, source, recvtag, comm, &req);
    if (err != MPI_SUCCESS) return err;
    if (request_state(req) == REQ_PENDING) { MPI_Cancel(&req); MPI_Request_free(&req); return ERR_DEADLOCK; }
    return MPI_Wait(&req, status);
}
int MPI_Sendrecv_replace(void *buf, int count, MPI_Datatype datatype, int dest, int sendtag, int source, int recvtag, MPI_Comm comm, MPI_Status *status) { return MPI_Sendrecv_replace_c(buf, count, datatype, dest, sendtag, source, recvtag, comm, status); }
int MPI_Sendrecv_replace_c(void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int sendtag, int source, int recvtag, MPI_Comm comm, MPI_Status *status) { return MPI_Sendrecv_c(buf, count, datatype, dest, sendtag, buf, count, datatype, source, recvtag, comm, status); }

int MPI_Session_attach_buffer(MPI_Session session, void *buffer, int size) { CHECK_SESSION(session); return buffer_attach(BUFFER_SESSION, (intptr_t)session, buffer, size); }
int MPI_Session_attach_buffer_c(MPI_Session session, void *buffer, MPI_Count size) { CHECK_SESSION(session); return buffer_attach(BUFFER_SESSION, (intptr_t)session, buffer, size); }
int MPI_Session_call_errhandler(MPI_Session session, int errorcode) { CHECK_SESSION(session); return errhandler_call(OBJ_SESSION, (intptr_t)session, errorcode); }
int MPI_Session_create_errhandler(MPI_Session_errhandler_function *session_errhandler_fn, MPI_Errhandler *errhandler) { return errhandler_create(OBJ_SESSION, (void (*)(void))session_errhandler_fn, errhandler); }
int MPI_Session_detach_buffer(MPI_Session session, void *buffer_addr, int *size) { CHECK_SESSION(session); return buffer_detach_int(BUFFER_SESSION, (intptr_t)session, buffer_addr, size); }
int MPI_Session_detach_buffer_c(MPI_Session session, void *buffer_addr, MPI_Count *size) { CHECK_SESSION(session); if (!size) return MPI_ERR_ARG; return buffer_detach(BUFFER_SESSION, (intptr_t)session, buffer_addr, size); }
int MPI_Session_finalize(MPI_Session *session) {
    if (!session) return MPI_ERR_ARG;
    CHECK_SESSION(*session);
    sessions_live[(intptr_t)*session - SESSION_OFFSET] = 0;
    buffer_drop(BUFFER_SESSION, (intptr_t)*session);
    errhandler_detach(OBJ_SESSION, (intptr_t)*session);
    *session = MPI_SESSION_NULL;
    return MPI_SUCCESS;
}
int MPI_Session_flush_buffer(MPI_Session session) { CHECK_SESSION(session); return MPI_SUCCESS; }
int MPI_Session_get_errhandler(MPI_Session session, MPI_Errhandler *errhandler) { CHECK_SESSION(session); return errhandler_get(OBJ_SESSION, (intptr_t)session, errhandler); }
int MPI_Session_get_info(MPI_Session session, MPI_Info *info_used) { CHECK_SESSION(session); return no_hints_in_use(info_used); }
int MPI_Session_get_nth_pset(MPI_Session session, MPI_Info info, int n, int *pset_len, char *pset_name) {
    CHECK_SESSION(session);
    if (!pset_len || n < 0 || n >= NUM_PSETS) return MPI_ERR_ARG;
    /* pset_len counts the null character. If it is 0, only the length is returned;
     * otherwise the name is truncated to fit (Section 11.3.3). */
    int len = (int)strlen(psets[n]) + 1;
    if (*pset_len > 0) {
        if (!pset_name) return MPI_ERR_ARG;
        int m = *pset_len < len ? *pset_len : len;
        memcpy(pset_name, psets[n], (size_t)m - 1);
        pset_name[m - 1] = '\0';
    }
    *pset_len = len;
    return MPI_SUCCESS;
}
int MPI_Session_get_num_psets(MPI_Session session, MPI_Info info, int *npset_names) {
    CHECK_SESSION(session);
    if (!npset_names) return MPI_ERR_ARG;
    *npset_names = NUM_PSETS;
    return MPI_SUCCESS;
}
/* MPI-5.0 Section 11.3.3 requires the key "mpi_size". */
int MPI_Session_get_pset_info(MPI_Session session, const char *pset_name, MPI_Info *info) {
    CHECK_SESSION(session);
    if (!pset_name || !info) return MPI_ERR_ARG;
    if (!is_pset(pset_name)) return MPI_ERR_ARG;
    const char *const keys[] = {"mpi_size"};
    const char *const values[] = {"1"};
    return info_new(info, 1, keys, values);
}
int MPI_Session_iflush_buffer(MPI_Session session, MPI_Request *request) { CHECK_SESSION(session); return buffer_iflush(request); }
int MPI_Session_init(MPI_Info info, MPI_Errhandler errhandler, MPI_Session *session) {
    if (!session) return MPI_ERR_ARG;
    int err = errhandler_check(OBJ_SESSION, errhandler);
    if (err != MPI_SUCCESS) return err;
    if (grow_array((void **)&sessions_live, &sessions_cap, num_sessions + 1, 1) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
    MPI_Session s = (MPI_Session)(intptr_t)(SESSION_OFFSET + num_sessions);
    if (errhandler_attach(OBJ_SESSION, (intptr_t)s, errhandler) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
    sessions_live[num_sessions++] = 1;
    *session = s;
    return MPI_SUCCESS;
}
int MPI_Session_set_errhandler(MPI_Session session, MPI_Errhandler errhandler) { CHECK_SESSION(session); return errhandler_set(OBJ_SESSION, (intptr_t)session, errhandler); }

int MPI_Ssend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Ssend_c(buf, count, datatype, dest, tag, comm); }
int MPI_Ssend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) {
    MPI_Request req;
    int err = MPI_Issend_c(buf, count, datatype, dest, tag, comm, &req);
    if (err != MPI_SUCCESS) return err;
    /* Without a posted receive, the send could never complete. */
    if (request_state(req) == REQ_PENDING) { MPI_Cancel(&req); MPI_Request_free(&req); return ERR_DEADLOCK; }
    return MPI_Wait(&req, MPI_STATUS_IGNORE);
}
int MPI_Ssend_init(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Ssend_init_c(buf, count, datatype, dest, tag, comm, request); }
int MPI_Ssend_init_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) {
    int err = MPI_Send_init_c(buf, count, datatype, dest, tag, comm, request);
    if (err == MPI_SUCCESS) persist_queue[(int)(intptr_t)*request - PERSIST_ID_OFFSET].synchronous = 1;
    return err;
}

int MPI_Start(MPI_Request *request) {
    int err = MPI_SUCCESS;
    if (!request) return MPI_ERR_ARG;
    /* MPI_REQUEST_NULL is not a persistent request either. */
    if (*request == MPI_REQUEST_NULL) return MPI_ERR_REQUEST;
    {
        int rid = (int)(intptr_t)*request;
        /* Only a persistent request can be started (Section 3.9). */
        if(rid < PERSIST_ID_OFFSET || rid >= PERSIST_ID_OFFSET + MAX_PERSIST_REQ) return MPI_ERR_REQUEST;
        {
            PersistReq *r = &persist_queue[rid - PERSIST_ID_OFFSET];
            if(!r->active) return MPI_ERR_REQUEST;
            /* A persistent request must not be started again while it is active. */
            if((r->coll_type == 101 || r->coll_type == 102) && r->p2p_req != MPI_REQUEST_NULL) return MPI_ERR_REQUEST;
            if(r->started) return MPI_ERR_REQUEST;
            switch(r->coll_type) {
                case 7: err = neighbor_exchange(r->comm, &r->nbr_send, &r->nbr_recv); r->started = err == MPI_SUCCESS; break;
                case 8: err = coll_run(r); r->started = err == MPI_SUCCESS; break;
                case 103: case 104: err = part_start(r); break;
                case 101: err = p2p_send(r->sendbuf, r->sendcount, r->sendtype, r->root, r->tag, r->comm, r->synchronous, &r->p2p_req); break;
                case 102: err = p2p_recv(r->recvbuf, r->recvcount, r->recvtype, r->root, r->tag, r->comm, &r->p2p_req); break;
            }
        }
    }
    /* The call that runs the operation can fail, for example a neighbourhood collective on
     * a communicator without a topology. */
    return err;
}
int MPI_Startall(int count, MPI_Request array_of_requests[]) {
    if (count < 0 || (count > 0 && !array_of_requests)) return MPI_ERR_ARG;
    int first_err = MPI_SUCCESS;
    for (int i = 0; i < count; i++) {
        int err = MPI_Start(&array_of_requests[i]);
        if (err != MPI_SUCCESS && first_err == MPI_SUCCESS) first_err = err;
    }
    return first_err;
}

int MPI_Status_get_error(const MPI_Status *status, int *error) { if (!status || !error) return MPI_ERR_ARG; *error = status->MPI_ERROR; return MPI_SUCCESS; }
int MPI_Status_get_source(const MPI_Status *status, int *source) { if (!status || !source) return MPI_ERR_ARG; *source = status->MPI_SOURCE; return MPI_SUCCESS; }
int MPI_Status_get_tag(const MPI_Status *status, int *tag) { if (!status || !tag) return MPI_ERR_ARG; *tag = status->MPI_TAG; return MPI_SUCCESS; }
int MPI_Status_set_cancelled(MPI_Status *status, int flag) { if(status)status->MPI_internal[STATUS_CANCELLED_IDX]=flag; return MPI_SUCCESS; }
/* Set the count of status to the packed size of count basic elements of datatype. */
static int set_elements(MPI_Status *status, MPI_Datatype datatype, MPI_Count count) {
    struct dtype *t = type_get(datatype);
    if (!t) return MPI_ERR_TYPE;
    if (count < 0) return MPI_ERR_COUNT;
    set_status_count(status, bytes_of_elements(t, count));
    return MPI_SUCCESS;
}
int MPI_Status_set_elements(MPI_Status *status, MPI_Datatype datatype, int count) { return set_elements(status, datatype, count); }
int MPI_Status_set_elements_c(MPI_Status *status, MPI_Datatype datatype, MPI_Count count) { return set_elements(status, datatype, count); }
int MPI_Status_set_elements_x(MPI_Status *status, MPI_Datatype datatype, MPI_Count count) { return set_elements(status, datatype, count); }
int MPI_Status_set_error(MPI_Status *status, int error) { if(status)status->MPI_ERROR=error; return MPI_SUCCESS; }
int MPI_Status_set_source(MPI_Status *status, int source) { if(status)status->MPI_SOURCE=source; return MPI_SUCCESS; }
int MPI_Status_set_tag(MPI_Status *status, int tag) { if(status)status->MPI_TAG=tag; return MPI_SUCCESS; }

int MPI_Test(MPI_Request *request, int *flag, MPI_Status *status) {
    if (!request || !flag) return MPI_ERR_ARG;
    if (greq_stale(*request)) return MPI_ERR_REQUEST;
    *flag = request_state(*request) != REQ_PENDING;
    return *flag ? MPI_Wait(request, status) : MPI_SUCCESS;
}
int MPI_Test_cancelled(const MPI_Status *status, int *flag) { if(flag)*flag=status?status->MPI_internal[STATUS_CANCELLED_IDX]:0; return MPI_SUCCESS; }
int MPI_Testall(int count, MPI_Request array_of_requests[], int *flag, MPI_Status array_of_statuses[]) {
    if (!flag) return MPI_ERR_ARG;
    int err = requests_check(count, array_of_requests);
    if (err != MPI_SUCCESS) return err;
    *flag = 1;
    for (int i = 0; i < count; i++) if (request_state(array_of_requests[i]) == REQ_PENDING) *flag = 0;
    return *flag ? MPI_Waitall(count, array_of_requests, array_of_statuses) : MPI_SUCCESS;
}
int MPI_Testany(int count, MPI_Request array_of_requests[], int *indx, int *flag, MPI_Status *status) {
    if (!indx || !flag) return MPI_ERR_ARG;
    int err = requests_check(count, array_of_requests);
    if (err != MPI_SUCCESS) return err;
    int active = 0;
    for (int i = 0; i < count; i++) {
        enum req_state st = request_state(array_of_requests[i]);
        if (st == REQ_INACTIVE) continue;
        active = 1;
        if (st == REQ_DONE) { *indx = i; *flag = 1; return MPI_Wait(&array_of_requests[i], status); }
    }
    *indx = MPI_UNDEFINED;
    *flag = !active;
    if (!active) set_empty_status(status);
    return MPI_SUCCESS;
}
int MPI_Testsome(int incount, MPI_Request array_of_requests[], int *outcount, int array_of_indices[], MPI_Status array_of_statuses[]) {
    if (!outcount) return MPI_ERR_ARG;
    int err = requests_check(incount, array_of_requests);
    if (err != MPI_SUCCESS) return err;
    int *errs = (int *)malloc((size_t)(incount > 0 ? incount : 1) * sizeof(int));
    if (!errs) return MPI_ERR_NO_MEM;
    int active = 0, n = 0;
    for (int i = 0; i < incount; i++) {
        enum req_state st = request_state(array_of_requests[i]);
        if (st == REQ_INACTIVE) continue;
        active = 1;
        if (st != REQ_DONE) continue;
        MPI_Status *s = status_at(array_of_statuses, n);
        array_of_indices[n] = i;
        errs[n++] = MPI_Wait(&array_of_requests[i], s);
    }
    *outcount = active ? n : MPI_UNDEFINED;
    err = multiple_result(n, errs, array_of_statuses);
    free(errs);
    return err;
}

int MPI_Topo_test(MPI_Comm comm, int *status) {
    CHECK_COMM(comm);
    const struct comm_topo *t = comm_topology(comm);
    if (status) *status = t ? t->kind : MPI_UNDEFINED;
    return MPI_SUCCESS;
}

/* --- Datatype constructors (MPI-5.0 Section 5.1) --- */
/* The constructors take their counts and displacements as int, MPI_Aint or MPI_Count. */
enum arg_kind { ARG_INT, ARG_AINT, ARG_COUNT };
static MPI_Count arg_at(const void *a, enum arg_kind kind, MPI_Count i) {
    switch (kind) {
    case ARG_INT: return ((const int *)a)[i];
    case ARG_AINT: return ((const MPI_Aint *)a)[i];
    default: return ((const MPI_Count *)a)[i];
    }
}

/* Check the old datatype and the result argument of a constructor. */
static int check_constructor(MPI_Datatype oldtype, MPI_Datatype *newtype, struct dtype **old) {
    if (!newtype) return MPI_ERR_ARG;
    *newtype = MPI_DATATYPE_NULL; /* what the user gets if the constructor fails */
    *old = type_get(oldtype);
    return *old ? MPI_SUCCESS : MPI_ERR_TYPE;
}

/* Hand the new datatype t to the user, or free it if err is not MPI_SUCCESS. On failure
 * the user's handle is MPI_DATATYPE_NULL. */
static int type_return(struct dtype *t, int err, MPI_Datatype *newtype) {
    if (err != MPI_SUCCESS) { type_release(t); *newtype = MPI_DATATYPE_NULL; return err; }
    t->user_refs = 1;
    *newtype = t->handle;
    return MPI_SUCCESS;
}

/* A datatype that is one block of count copies of old: MPI_Type_contiguous, MPI_Type_dup
 * and MPI_Type_create_resized. */
static struct dtype *type_one_block(struct dtype *old, MPI_Count count) {
    struct dtype *t = type_alloc(LAYOUT_BLOCKS, 1);
    if (!t) return NULL;
    set_block(t, 0, 0, count, old);
    type_finish(t);
    return t;
}

static int type_contiguous(MPI_Count count, MPI_Datatype oldtype, MPI_Datatype *newtype, int large) {
    struct dtype *old, *t;
    int err = check_constructor(oldtype, newtype, &old);
    if (err != MPI_SUCCESS) return err;
    if (count < 0) return MPI_ERR_COUNT;
    if (!(t = type_one_block(old, count))) return MPI_ERR_NO_MEM;
    err = type_set_combiner(t, MPI_COMBINER_CONTIGUOUS, large, 1, 1);
    if (err == MPI_SUCCESS) { put_count(t, count); put_type(t, old); }
    return type_return(t, err, newtype);
}

/* MPI_Type_vector, with the stride in extents of oldtype, and MPI_Type_create_hvector,
 * with the stride in bytes. */
static int type_vector(int combiner, MPI_Count count, MPI_Count blocklength, MPI_Count stride, MPI_Datatype oldtype, MPI_Datatype *newtype, int large) {
    struct dtype *old, *t;
    int err = check_constructor(oldtype, newtype, &old);
    if (err != MPI_SUCCESS) return err;
    if (count < 0) return MPI_ERR_COUNT;
    if (blocklength < 0) return MPI_ERR_ARG;
    if (!(t = type_alloc(LAYOUT_VECTOR, 1))) return MPI_ERR_NO_MEM;
    t->count = count;
    t->blocklen = blocklength;
    t->stride = (MPI_Aint)(combiner == MPI_COMBINER_HVECTOR ? stride : stride * (old->ub - old->lb));
    t->children[0] = old;
    type_ref(old);
    type_finish(t);
    err = type_set_combiner(t, combiner, large, 3, 1);
    if (err == MPI_SUCCESS) {
        put_count(t, count);
        put_count(t, blocklength);
        if (combiner == MPI_COMBINER_HVECTOR) put_addr(t, stride); else put_count(t, stride);
        put_type(t, old);
    }
    return type_return(t, err, newtype);
}

/* MPI_Type_indexed, MPI_Type_create_hindexed, MPI_Type_create_indexed_block and
 * MPI_Type_create_hindexed_block. The block variants have the single block length
 * blocklength. The h variants take displacements in bytes, the others in extents of
 * oldtype. */
static int type_indexed(int combiner, MPI_Count count, const void *blocklengths, MPI_Count blocklength, enum arg_kind blen_kind, const void *displacements, enum arg_kind disp_kind, MPI_Datatype oldtype, MPI_Datatype *newtype, int large) {
    int block = combiner == MPI_COMBINER_INDEXED_BLOCK || combiner == MPI_COMBINER_HINDEXED_BLOCK;
    int in_bytes = combiner == MPI_COMBINER_HINDEXED || combiner == MPI_COMBINER_HINDEXED_BLOCK;
    struct dtype *old, *t;
    int err = check_constructor(oldtype, newtype, &old);
    if (err != MPI_SUCCESS) return err;
    if (count < 0) return MPI_ERR_COUNT;
    if (count > 0 && (!displacements || (!block && !blocklengths))) return MPI_ERR_ARG;
    if (block && blocklength < 0) return MPI_ERR_ARG;
    for (MPI_Count j = 0; j < count && !block; j++)
        if (arg_at(blocklengths, blen_kind, j) < 0) return MPI_ERR_ARG;
    if (!(t = type_alloc(LAYOUT_BLOCKS, count))) return MPI_ERR_NO_MEM;
    MPI_Aint unit = in_bytes ? 1 : old->ub - old->lb;
    for (MPI_Count j = 0; j < count; j++)
        set_block(t, j, (MPI_Aint)arg_at(displacements, disp_kind, j) * unit,
                  block ? blocklength : arg_at(blocklengths, blen_kind, j), old);
    type_finish(t);
    err = type_set_combiner(t, combiner, large, 1 + (block ? 1 : count) + count, 1);
    if (err == MPI_SUCCESS) {
        put_count(t, count);
        if (block) put_count(t, blocklength);
        for (MPI_Count j = 0; j < count && !block; j++) put_count(t, arg_at(blocklengths, blen_kind, j));
        for (MPI_Count j = 0; j < count; j++) {
            MPI_Count d = arg_at(displacements, disp_kind, j);
            if (in_bytes) put_addr(t, d); else put_count(t, d);
        }
        put_type(t, old);
    }
    return type_return(t, err, newtype);
}

static int type_struct(MPI_Count count, const void *blocklengths, enum arg_kind blen_kind, const void *displacements, enum arg_kind disp_kind, const MPI_Datatype types[], MPI_Datatype *newtype, int large) {
    struct dtype *t;
    if (!newtype) return MPI_ERR_ARG;
    *newtype = MPI_DATATYPE_NULL;
    if (count < 0) return MPI_ERR_COUNT;
    if (count > 0 && (!blocklengths || !displacements || !types)) return MPI_ERR_ARG;
    for (MPI_Count j = 0; j < count; j++) {
        if (!type_get(types[j])) return MPI_ERR_TYPE;
        if (arg_at(blocklengths, blen_kind, j) < 0) return MPI_ERR_ARG;
    }
    if (!(t = type_alloc(LAYOUT_BLOCKS, count))) return MPI_ERR_NO_MEM;
    for (MPI_Count j = 0; j < count; j++)
        set_block(t, j, (MPI_Aint)arg_at(displacements, disp_kind, j), arg_at(blocklengths, blen_kind, j), type_get(types[j]));
    type_finish(t);
    /* Without explicit bounds, the extent is rounded up to a multiple of the largest
     * alignment of an element, as for a C struct (Section 5.1.6). */
    if (!t->markers && t->size > 0) {
        MPI_Aint ex = t->ub - t->lb, rem = ((ex % t->align) + t->align) % t->align;
        if (rem) t->ub += t->align - rem;
    }
    int err = type_set_combiner(t, MPI_COMBINER_STRUCT, large, 1 + 2 * count, count);
    if (err == MPI_SUCCESS) {
        put_count(t, count);
        for (MPI_Count j = 0; j < count; j++) put_count(t, arg_at(blocklengths, blen_kind, j));
        for (MPI_Count j = 0; j < count; j++) put_addr(t, arg_at(displacements, disp_kind, j));
        for (MPI_Count j = 0; j < count; j++) put_type(t, type_get(types[j]));
    }
    return type_return(t, err, newtype);
}

static int type_resized(MPI_Datatype oldtype, MPI_Count lb, MPI_Count extent, MPI_Datatype *newtype, int large) {
    struct dtype *old, *t;
    int err = check_constructor(oldtype, newtype, &old);
    if (err != MPI_SUCCESS) return err;
    if (!(t = type_one_block(old, 1))) return MPI_ERR_NO_MEM;
    t->lb = (MPI_Aint)lb;
    t->ub = (MPI_Aint)(lb + extent);
    t->markers = 1;
    err = type_set_combiner(t, MPI_COMBINER_RESIZED, large, 2, 1);
    if (err == MPI_SUCCESS) { put_addr(t, lb); put_addr(t, extent); put_type(t, old); }
    return type_return(t, err, newtype);
}

/* One dimension of a subarray or a distributed array: nblocks blocks of copies of prev,
 * block j starting offsets[j] copies in and blens[j] copies long. The bounds are 0 and
 * size copies of prev. The reference to prev passes to the new datatype, which is NULL if
 * memory runs out. */
static struct dtype *type_dimension(struct dtype *prev, MPI_Count nblocks, const MPI_Count *offsets, const MPI_Count *blens, MPI_Count size) {
    struct dtype *t = type_alloc(LAYOUT_BLOCKS, nblocks);
    if (t) {
        MPI_Aint ex = prev->ub - prev->lb;
        for (MPI_Count j = 0; j < nblocks; j++) set_block(t, j, (MPI_Aint)offsets[j] * ex, blens[j], prev);
        type_finish(t);
        t->lb = 0;
        t->ub = (MPI_Aint)size * ex;
        t->markers = 1;
    }
    type_release(prev);
    return t;
}

static int type_subarray(int ndims, const void *sizes, const void *subsizes, const void *starts, enum arg_kind kind, int order, MPI_Datatype oldtype, MPI_Datatype *newtype, int large) {
    struct dtype *old, *t;
    int err = check_constructor(oldtype, newtype, &old);
    if (err != MPI_SUCCESS) return err;
    if (ndims <= 0 || !sizes || !subsizes || !starts || (order != MPI_ORDER_C && order != MPI_ORDER_FORTRAN)) return MPI_ERR_ARG;
    for (int i = 0; i < ndims; i++) {
        MPI_Count n = arg_at(sizes, kind, i), m = arg_at(subsizes, kind, i), s = arg_at(starts, kind, i);
        if (n <= 0 || m <= 0 || m > n || s < 0 || s > n - m) return MPI_ERR_ARG;
    }
    /* The innermost dimension is the last in C order and the first in Fortran order. */
    t = old;
    type_ref(t);
    for (int k = 0; k < ndims && t; k++) {
        int i = order == MPI_ORDER_C ? ndims - 1 - k : k;
        MPI_Count start = arg_at(starts, kind, i), subsize = arg_at(subsizes, kind, i);
        t = type_dimension(t, 1, &start, &subsize, arg_at(sizes, kind, i));
    }
    if (!t) return MPI_ERR_NO_MEM;
    err = type_set_combiner(t, MPI_COMBINER_SUBARRAY, large, 2 + 3 * (MPI_Count)ndims, 1);
    if (err == MPI_SUCCESS) {
        put_int(t, ndims);
        for (int i = 0; i < ndims; i++) put_count(t, arg_at(sizes, kind, i));
        for (int i = 0; i < ndims; i++) put_count(t, arg_at(subsizes, kind, i));
        for (int i = 0; i < ndims; i++) put_count(t, arg_at(starts, kind, i));
        put_int(t, order);
        put_type(t, old);
    }
    return type_return(t, err, newtype);
}

/* The function cyclic() of Section 5.1.4: the part of one dimension of gsize copies of
 * prev that process r of psize holds, in blocks of darg copies. Block and undistributed
 * dimensions reduce to cyclic ones. */
static struct dtype *type_darray_dimension(struct dtype *prev, MPI_Count gsize, int distrib, int darg, int psize, int r) {
    MPI_Count d;
    if (distrib == MPI_DISTRIBUTE_NONE) d = gsize;
    else if (darg != MPI_DISTRIBUTE_DFLT_DARG) d = darg;
    else if (distrib == MPI_DISTRIBUTE_BLOCK) d = (gsize + psize - 1) / psize;
    else d = 1;
    MPI_Count nblocks = (gsize + d - 1) / d, count = nblocks / psize, last = d;
    if (r < nblocks - count * psize) count++;
    MPI_Count in_last_cycle = gsize % (psize * d);
    if (in_last_cycle != 0) {
        last = in_last_cycle - d * r;
        if (last > d || last <= 0) last = d;
    }
    size_t n = count > 0 ? (size_t)count : 1;
    MPI_Count *offsets = (MPI_Count *)malloc(n * sizeof(MPI_Count));
    MPI_Count *blens = (MPI_Count *)malloc(n * sizeof(MPI_Count));
    if (!offsets || !blens) { free(offsets); free(blens); type_release(prev); return NULL; }
    for (MPI_Count b = 0; b < count; b++) {
        offsets[b] = r * d + b * psize * d;
        blens[b] = b == count - 1 ? last : d;
    }
    struct dtype *t = type_dimension(prev, count, offsets, blens, gsize);
    free(offsets);
    free(blens);
    return t;
}

static int type_darray(int size, int rank, int ndims, const void *gsizes, enum arg_kind kind, const int distribs[], const int dargs[], const int psizes[], int order, MPI_Datatype oldtype, MPI_Datatype *newtype, int large) {
    struct dtype *old, *t;
    int err = check_constructor(oldtype, newtype, &old);
    if (err != MPI_SUCCESS) return err;
    if (size <= 0 || rank < 0 || rank >= size || ndims <= 0 || !gsizes || !distribs || !dargs || !psizes ||
        (order != MPI_ORDER_C && order != MPI_ORDER_FORTRAN))
        return MPI_ERR_ARG;
    MPI_Count nprocs = 1;
    for (int i = 0; i < ndims; i++) {
        MPI_Count g = arg_at(gsizes, kind, i);
        int d = distribs[i], a = dargs[i], p = psizes[i];
        if (g <= 0 || p <= 0 || nprocs * p > size) return MPI_ERR_ARG;
        if (d != MPI_DISTRIBUTE_BLOCK && d != MPI_DISTRIBUTE_CYCLIC && d != MPI_DISTRIBUTE_NONE) return MPI_ERR_ARG;
        if (d == MPI_DISTRIBUTE_NONE ? p != 1 : a != MPI_DISTRIBUTE_DFLT_DARG && a <= 0) return MPI_ERR_ARG;
        if (d == MPI_DISTRIBUTE_BLOCK && a != MPI_DISTRIBUTE_DFLT_DARG && (MPI_Count)a * p < g) return MPI_ERR_ARG;
        nprocs *= p;
    }
    if (nprocs != size) return MPI_ERR_ARG;
    /* The coordinates of rank in the row-major process grid. */
    int *coords = (int *)malloc((size_t)ndims * sizeof(int));
    if (!coords) return MPI_ERR_NO_MEM;
    for (int i = 0, rest = rank, stride = size; i < ndims; i++) {
        stride /= psizes[i];
        coords[i] = rest / stride;
        rest %= stride;
    }
    t = old;
    type_ref(t);
    for (int k = 0; k < ndims && t; k++) {
        int i = order == MPI_ORDER_C ? ndims - 1 - k : k;
        t = type_darray_dimension(t, arg_at(gsizes, kind, i), distribs[i], dargs[i], psizes[i], coords[i]);
    }
    free(coords);
    if (!t) return MPI_ERR_NO_MEM;
    err = type_set_combiner(t, MPI_COMBINER_DARRAY, large, 4 + 4 * (MPI_Count)ndims, 1);
    if (err == MPI_SUCCESS) {
        put_int(t, size);
        put_int(t, rank);
        put_int(t, ndims);
        for (int i = 0; i < ndims; i++) put_count(t, arg_at(gsizes, kind, i));
        for (int i = 0; i < ndims; i++) put_int(t, distribs[i]);
        for (int i = 0; i < ndims; i++) put_int(t, dargs[i]);
        for (int i = 0; i < ndims; i++) put_int(t, psizes[i]);
        put_int(t, order);
        put_type(t, old);
    }
    return type_return(t, err, newtype);
}

/* The datatypes that MPI_Type_create_f90_integer, _real and _complex return are unnamed
 * predefined datatypes: the same arguments give the same handle, which cannot be freed
 * (Section 19.1.9). The sizes follow the "external32" rules of that section. */
struct f90_type { int combiner, p, r; struct dtype *t; };
static struct f90_type *f90_types = NULL;
static int num_f90_types = 0, f90_types_cap = 0;

static int type_f90(int combiner, int p, int r, MPI_Datatype *newtype) {
    static const MPI_Datatype reals[] = { MPI_REAL4, MPI_REAL8, MPI_REAL16 };
    static const MPI_Datatype complexes[] = { MPI_COMPLEX8, MPI_COMPLEX16, MPI_COMPLEX32 };
    MPI_Datatype base;
    int pp = p == MPI_UNDEFINED ? 0 : p, rr = r == MPI_UNDEFINED ? 0 : r;
    if (!newtype) return MPI_ERR_ARG;
    *newtype = MPI_DATATYPE_NULL;
    if (pp < 0 || rr < 0) return MPI_ERR_ARG;
    /* MPI_Type_create_f90_real and _complex need p or r, and _integer needs r (Section
     * 19.1.9). */
    if (r == MPI_UNDEFINED && (p == MPI_UNDEFINED || combiner == MPI_COMBINER_F90_INTEGER)) return MPI_ERR_ARG;
    if (combiner == MPI_COMBINER_F90_INTEGER) {
        if (rr > 38) return MPI_ERR_ARG;
        base = rr <= 2 ? MPI_INTEGER1 : rr <= 4 ? MPI_INTEGER2 : rr <= 9 ? MPI_INTEGER4 : rr <= 18 ? MPI_INTEGER8 : MPI_INTEGER16;
    } else {
        if (pp > 33 || rr > 4931) return MPI_ERR_ARG;
        int k = pp > 15 || rr > 307 ? 2 : pp > 6 || rr > 37 ? 1 : 0;
        base = combiner == MPI_COMBINER_F90_REAL ? reals[k] : complexes[k];
    }
    for (int i = 0; i < num_f90_types; i++) {
        struct f90_type *f = &f90_types[i];
        if (f->combiner == combiner && f->p == p && f->r == r) { *newtype = f->t->handle; return MPI_SUCCESS; }
    }
    if (grow_array((void **)&f90_types, &f90_types_cap, num_f90_types + 1, sizeof(*f90_types)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
    struct dtype *t = type_one_block(type_get(base), 1);
    if (!t) return MPI_ERR_NO_MEM;
    t->predefined = t->committed = 1;
    int err = type_set_combiner(t, combiner, 0, 2, 0);
    if (err != MPI_SUCCESS) { type_release(t); return err; }
    if (combiner != MPI_COMBINER_F90_INTEGER) put_int(t, p);
    put_int(t, r);
    f90_types[num_f90_types++] = (struct f90_type){ combiner, p, r, t };
    *newtype = t->handle;
    return MPI_SUCCESS;
}

static int type_envelope(MPI_Datatype datatype, MPI_Count *ni, MPI_Count *na, MPI_Count *nc, MPI_Count *nd, int *combiner) {
    struct dtype *t = type_get(datatype);
    if (!t) return MPI_ERR_TYPE;
    if (!ni || !na || !nc || !nd || !combiner) return MPI_ERR_ARG;
    *ni = t->ni; *na = t->na; *nc = t->nc; *nd = t->nd;
    *combiner = t->combiner;
    return MPI_SUCCESS;
}

/* The datatypes returned are the handles of the datatypes used in the constructor. A
 * derived one gets another reference, which the user frees with MPI_Type_free. */
static int type_contents(MPI_Datatype datatype, MPI_Count max_integers, MPI_Count max_addresses, MPI_Count max_large_counts, MPI_Count max_datatypes, int ints[], MPI_Aint addrs[], MPI_Count counts[], MPI_Datatype types[]) {
    struct dtype *t = type_get(datatype);
    if (!t || t->combiner == MPI_COMBINER_NAMED) return MPI_ERR_TYPE;
    if (max_integers < t->ni || max_addresses < t->na || max_large_counts < t->nc || max_datatypes < t->nd) return MPI_ERR_ARG;
    if ((t->ni && !ints) || (t->na && !addrs) || (t->nc && !counts) || (t->nd && !types)) return MPI_ERR_ARG;
    if (t->ni) memcpy(ints, t->ints, (size_t)t->ni * sizeof(int));
    if (t->na) memcpy(addrs, t->addrs, (size_t)t->na * sizeof(MPI_Aint));
    if (t->nc) memcpy(counts, t->counts, (size_t)t->nc * sizeof(MPI_Count));
    for (MPI_Count j = 0; j < t->nd; j++) {
        struct dtype *c = type_get(t->types[j]);
        types[j] = t->types[j];
        if (!c->predefined) { type_ref(c); c->user_refs++; }
    }
    return MPI_SUCCESS;
}

static int type_extent(MPI_Datatype datatype, MPI_Count *lb, MPI_Count *extent, int true_extent) {
    struct dtype *t = type_get(datatype);
    if (!t) return MPI_ERR_TYPE;
    *lb = true_extent ? t->true_lb : t->lb;
    *extent = true_extent ? t->true_ub - t->true_lb : t->ub - t->lb;
    return MPI_SUCCESS;
}

static int type_size(MPI_Datatype datatype, MPI_Count *size) {
    struct dtype *t = type_get(datatype);
    if (!t) return MPI_ERR_TYPE;
    if (!size) return MPI_ERR_ARG;
    *size = t->size;
    return MPI_SUCCESS;
}

int MPI_Type_commit(MPI_Datatype *datatype) {
    if (!datatype) return MPI_ERR_ARG;
    struct dtype *t = type_get(*datatype);
    if (!t) return MPI_ERR_TYPE;
    t->committed = 1;
    return MPI_SUCCESS;
}
int MPI_Type_contiguous(int count, MPI_Datatype oldtype, MPI_Datatype *newtype) { return type_contiguous(count, oldtype, newtype, 0); }
int MPI_Type_contiguous_c(MPI_Count count, MPI_Datatype oldtype, MPI_Datatype *newtype) { return type_contiguous(count, oldtype, newtype, 1); }
int MPI_Type_create_darray(int size, int rank, int ndims, const int array_of_gsizes[], const int array_of_distribs[], const int array_of_dargs[], const int array_of_psizes[], int order, MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_darray(size, rank, ndims, array_of_gsizes, ARG_INT, array_of_distribs, array_of_dargs, array_of_psizes, order, oldtype, newtype, 0);
}
int MPI_Type_create_darray_c(int size, int rank, int ndims, const MPI_Count array_of_gsizes[], const int array_of_distribs[], const int array_of_dargs[], const int array_of_psizes[], int order, MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_darray(size, rank, ndims, array_of_gsizes, ARG_COUNT, array_of_distribs, array_of_dargs, array_of_psizes, order, oldtype, newtype, 1);
}
int MPI_Type_create_hindexed(int count, const int array_of_blocklengths[], const MPI_Aint array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_indexed(MPI_COMBINER_HINDEXED, count, array_of_blocklengths, 0, ARG_INT, array_of_displacements, ARG_AINT, oldtype, newtype, 0);
}
int MPI_Type_create_hindexed_c(MPI_Count count, const MPI_Count array_of_blocklengths[], const MPI_Count array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_indexed(MPI_COMBINER_HINDEXED, count, array_of_blocklengths, 0, ARG_COUNT, array_of_displacements, ARG_COUNT, oldtype, newtype, 1);
}
int MPI_Type_create_hindexed_block(int count, int blocklength, const MPI_Aint array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_indexed(MPI_COMBINER_HINDEXED_BLOCK, count, NULL, blocklength, ARG_INT, array_of_displacements, ARG_AINT, oldtype, newtype, 0);
}
int MPI_Type_create_hindexed_block_c(MPI_Count count, MPI_Count blocklength, const MPI_Count array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_indexed(MPI_COMBINER_HINDEXED_BLOCK, count, NULL, blocklength, ARG_COUNT, array_of_displacements, ARG_COUNT, oldtype, newtype, 1);
}
int MPI_Type_create_hvector(int count, int blocklength, MPI_Aint stride, MPI_Datatype oldtype, MPI_Datatype *newtype) { return type_vector(MPI_COMBINER_HVECTOR, count, blocklength, stride, oldtype, newtype, 0); }
int MPI_Type_create_hvector_c(MPI_Count count, MPI_Count blocklength, MPI_Count stride, MPI_Datatype oldtype, MPI_Datatype *newtype) { return type_vector(MPI_COMBINER_HVECTOR, count, blocklength, stride, oldtype, newtype, 1); }
int MPI_Type_create_indexed_block(int count, int blocklength, const int array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_indexed(MPI_COMBINER_INDEXED_BLOCK, count, NULL, blocklength, ARG_INT, array_of_displacements, ARG_INT, oldtype, newtype, 0);
}
int MPI_Type_create_indexed_block_c(MPI_Count count, MPI_Count blocklength, const MPI_Count array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_indexed(MPI_COMBINER_INDEXED_BLOCK, count, NULL, blocklength, ARG_COUNT, array_of_displacements, ARG_COUNT, oldtype, newtype, 1);
}
int MPI_Type_create_keyval(MPI_Type_copy_attr_function *type_copy_attr_fn, MPI_Type_delete_attr_function *type_delete_attr_fn, int *type_keyval, void *extra_state) {
    if (!type_keyval) return MPI_ERR_ARG;
    struct keyval *kv = keyval_create(OBJ_TYPE, type_keyval, extra_state);
    if (!kv) return MPI_ERR_NO_MEM;
    kv->copy = type_copy_attr_fn == MPI_TYPE_NULL_COPY_FN ? COPY_NONE
             : type_copy_attr_fn == MPI_TYPE_DUP_FN       ? COPY_VALUE : COPY_CALL;
    kv->copy_fn.type = type_copy_attr_fn;
    kv->delete_fn.type = type_delete_attr_fn;
    return MPI_SUCCESS;
}
int MPI_Type_create_resized(MPI_Datatype oldtype, MPI_Aint lb, MPI_Aint extent, MPI_Datatype *newtype) { return type_resized(oldtype, lb, extent, newtype, 0); }
int MPI_Type_create_resized_c(MPI_Datatype oldtype, MPI_Count lb, MPI_Count extent, MPI_Datatype *newtype) { return type_resized(oldtype, lb, extent, newtype, 1); }
int MPI_Type_create_struct(int count, const int array_of_blocklengths[], const MPI_Aint array_of_displacements[], const MPI_Datatype array_of_types[], MPI_Datatype *newtype) {
    return type_struct(count, array_of_blocklengths, ARG_INT, array_of_displacements, ARG_AINT, array_of_types, newtype, 0);
}
int MPI_Type_create_struct_c(MPI_Count count, const MPI_Count array_of_blocklengths[], const MPI_Count array_of_displacements[], const MPI_Datatype array_of_types[], MPI_Datatype *newtype) {
    return type_struct(count, array_of_blocklengths, ARG_COUNT, array_of_displacements, ARG_COUNT, array_of_types, newtype, 1);
}
int MPI_Type_create_subarray(int ndims, const int array_of_sizes[], const int array_of_subsizes[], const int array_of_starts[], int order, MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_subarray(ndims, array_of_sizes, array_of_subsizes, array_of_starts, ARG_INT, order, oldtype, newtype, 0);
}
int MPI_Type_create_subarray_c(int ndims, const MPI_Count array_of_sizes[], const MPI_Count array_of_subsizes[], const MPI_Count array_of_starts[], int order, MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_subarray(ndims, array_of_sizes, array_of_subsizes, array_of_starts, ARG_COUNT, order, oldtype, newtype, 1);
}
int MPI_Type_delete_attr(MPI_Datatype datatype, int type_keyval) {
    if (datatype == MPI_DATATYPE_NULL) return MPI_ERR_TYPE;
    if (!keyval_lookup(OBJ_TYPE, type_keyval)) return MPI_ERR_KEYVAL;
    return attr_delete(OBJ_TYPE, (intptr_t)datatype, type_keyval);
}
int MPI_Type_dup(MPI_Datatype oldtype, MPI_Datatype *newtype) {
    struct dtype *old, *t;
    int err = check_constructor(oldtype, newtype, &old);
    if (err != MPI_SUCCESS) return err;
    if (!(t = type_one_block(old, 1))) return MPI_ERR_NO_MEM;
    t->committed = old->committed;
    err = type_set_combiner(t, MPI_COMBINER_DUP, 0, 0, 1);
    if (err == MPI_SUCCESS) {
        put_type(t, old);
        err = attr_copy_all(OBJ_TYPE, (intptr_t)oldtype, (intptr_t)t->handle);
    }
    return type_return(t, err, newtype);
}
int MPI_Type_free(MPI_Datatype *datatype) {
    if (!datatype) return MPI_ERR_ARG;
    struct dtype *t = type_get(*datatype);
    /* A handle the user has freed already may still name a datatype that another datatype
     * or a request uses; freeing it again would drop their reference. */
    if (!t || t->predefined || t->user_refs <= 0) return MPI_ERR_TYPE;
    if (t->user_refs <= 1) {
        /* If a delete callback fails, the datatype is not freed. */
        int err = attr_delete_all(OBJ_TYPE, (intptr_t)*datatype);
        if (err != MPI_SUCCESS) return err;
        drop_object_name(OBJ_TYPE, (intptr_t)*datatype);
    }
    t->user_refs--;
    type_release(t);
    *datatype = MPI_DATATYPE_NULL;
    return MPI_SUCCESS;
}
int MPI_Type_free_keyval(int *type_keyval) { return keyval_free(OBJ_TYPE, type_keyval); }
int MPI_Type_get_attr(MPI_Datatype datatype, int type_keyval, void *attribute_val, int *flag) {
    return datatype == MPI_DATATYPE_NULL ? MPI_ERR_TYPE : attr_get(OBJ_TYPE, (intptr_t)datatype, type_keyval, attribute_val, flag);
}
int MPI_Type_get_contents(MPI_Datatype datatype, int max_integers, int max_addresses, int max_datatypes, int array_of_integers[], MPI_Aint array_of_addresses[], MPI_Datatype array_of_datatypes[]) {
    struct dtype *t = type_get(datatype);
    /* A datatype made by a large-count constructor needs MPI_Type_get_contents_c (MPI-5.0 Section 5.1.13). */
    if (t && t->nc > 0) return MPI_ERR_TYPE;
    return type_contents(datatype, max_integers, max_addresses, 0, max_datatypes, array_of_integers, array_of_addresses, NULL, array_of_datatypes);
}
int MPI_Type_get_contents_c(MPI_Datatype datatype, MPI_Count max_integers, MPI_Count max_addresses, MPI_Count max_large_counts, MPI_Count max_datatypes, int array_of_integers[], MPI_Aint array_of_addresses[], MPI_Count array_of_large_counts[], MPI_Datatype array_of_datatypes[]) {
    return type_contents(datatype, max_integers, max_addresses, max_large_counts, max_datatypes, array_of_integers, array_of_addresses, array_of_large_counts, array_of_datatypes);
}
int MPI_Type_get_envelope(MPI_Datatype datatype, int *num_integers, int *num_addresses, int *num_datatypes, int *combiner) {
    MPI_Count ni = 0, na = 0, nc = 0, nd = 0;
    if (!num_integers || !num_addresses || !num_datatypes) return MPI_ERR_ARG;
    int err = type_envelope(datatype, &ni, &na, &nc, &nd, combiner);
    if (err != MPI_SUCCESS) return err;
    /* A datatype made by a large-count constructor needs MPI_Type_get_envelope_c (MPI-5.0 Section 5.1.13). */
    if (nc > 0) return MPI_ERR_TYPE;
    *num_integers = (int)ni;
    *num_addresses = (int)na;
    *num_datatypes = (int)nd;
    return MPI_SUCCESS;
}
int MPI_Type_get_envelope_c(MPI_Datatype datatype, MPI_Count *num_integers, MPI_Count *num_addresses, MPI_Count *num_large_counts, MPI_Count *num_datatypes, int *combiner) { return type_envelope(datatype, num_integers, num_addresses, num_large_counts, num_datatypes, combiner); }
int MPI_Type_get_extent(MPI_Datatype datatype, MPI_Aint *lb, MPI_Aint *extent) {
    MPI_Count l = 0, e = 0;
    if (!lb || !extent) return MPI_ERR_ARG;
    int err = type_extent(datatype, &l, &e, 0);
    if (err == MPI_SUCCESS) { *lb = (MPI_Aint)l; *extent = (MPI_Aint)e; }
    return err;
}
int MPI_Type_get_extent_c(MPI_Datatype datatype, MPI_Count *lb, MPI_Count *extent) { return lb && extent ? type_extent(datatype, lb, extent, 0) : MPI_ERR_ARG; }
int MPI_Type_get_extent_x(MPI_Datatype datatype, MPI_Count *lb, MPI_Count *extent) { return lb && extent ? type_extent(datatype, lb, extent, 0) : MPI_ERR_ARG; }
int MPI_Type_get_name(MPI_Datatype datatype, char *type_name, int *resultlen) {
    const char *default_name = predefined_type_name(datatype);
    return get_object_name(OBJ_TYPE, (intptr_t)datatype, default_name ? default_name : "", type_name, resultlen);
}
int MPI_Type_get_true_extent(MPI_Datatype datatype, MPI_Aint *true_lb, MPI_Aint *true_extent) {
    MPI_Count l = 0, e = 0;
    if (!true_lb || !true_extent) return MPI_ERR_ARG;
    int err = type_extent(datatype, &l, &e, 1);
    if (err == MPI_SUCCESS) { *true_lb = (MPI_Aint)l; *true_extent = (MPI_Aint)e; }
    return err;
}
int MPI_Type_get_true_extent_c(MPI_Datatype datatype, MPI_Count *true_lb, MPI_Count *true_extent) { return true_lb && true_extent ? type_extent(datatype, true_lb, true_extent, 1) : MPI_ERR_ARG; }
int MPI_Type_get_true_extent_x(MPI_Datatype datatype, MPI_Count *true_lb, MPI_Count *true_extent) { return true_lb && true_extent ? type_extent(datatype, true_lb, true_extent, 1) : MPI_ERR_ARG; }
/* Only the named pair types exist; any other combination gives MPI_DATATYPE_NULL (MPI-5.0
 * Section 6.9.4). */
int MPI_Type_get_value_index(MPI_Datatype value_type, MPI_Datatype index_type, MPI_Datatype *pair_type) {
    static const struct { MPI_Datatype value, index, pair; } pairs[] = {
        { MPI_FLOAT, MPI_INT, MPI_FLOAT_INT }, { MPI_DOUBLE, MPI_INT, MPI_DOUBLE_INT },
        { MPI_LONG, MPI_INT, MPI_LONG_INT }, { MPI_INT, MPI_INT, MPI_2INT },
        { MPI_SHORT, MPI_INT, MPI_SHORT_INT }, { MPI_LONG_DOUBLE, MPI_INT, MPI_LONG_DOUBLE_INT },
        { MPI_REAL, MPI_REAL, MPI_2REAL }, { MPI_DOUBLE_PRECISION, MPI_DOUBLE_PRECISION, MPI_2DOUBLE_PRECISION },
        { MPI_INTEGER, MPI_INTEGER, MPI_2INTEGER },
    };
    if (!pair_type) return MPI_ERR_ARG;
    if (!type_get(value_type) || !type_get(index_type)) return MPI_ERR_TYPE;
    *pair_type = MPI_DATATYPE_NULL;
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++)
        if (pairs[i].value == value_type && pairs[i].index == index_type) *pair_type = pairs[i].pair;
    return MPI_SUCCESS;
}
int MPI_Type_indexed(int count, const int array_of_blocklengths[], const int array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_indexed(MPI_COMBINER_INDEXED, count, array_of_blocklengths, 0, ARG_INT, array_of_displacements, ARG_INT, oldtype, newtype, 0);
}
int MPI_Type_indexed_c(MPI_Count count, const MPI_Count array_of_blocklengths[], const MPI_Count array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) {
    return type_indexed(MPI_COMBINER_INDEXED, count, array_of_blocklengths, 0, ARG_COUNT, array_of_displacements, ARG_COUNT, oldtype, newtype, 1);
}
/* The Fortran datatype of a type class and a size in bytes (MPI-5.0 Section 19.1.9). */
int MPI_Type_match_size(int typeclass, int size, MPI_Datatype *datatype) {
    static const struct { int typeclass, size; MPI_Datatype type; } matches[] = {
        { MPIX_TYPECLASS_LOGICAL, 1, MPI_LOGICAL1 }, { MPIX_TYPECLASS_LOGICAL, 2, MPI_LOGICAL2 },
        { MPIX_TYPECLASS_LOGICAL, 4, MPI_LOGICAL4 }, { MPIX_TYPECLASS_LOGICAL, 8, MPI_LOGICAL8 },
        { MPIX_TYPECLASS_LOGICAL, 16, MPI_LOGICAL16 },
        { MPI_TYPECLASS_INTEGER, 1, MPI_INTEGER1 }, { MPI_TYPECLASS_INTEGER, 2, MPI_INTEGER2 },
        { MPI_TYPECLASS_INTEGER, 4, MPI_INTEGER4 }, { MPI_TYPECLASS_INTEGER, 8, MPI_INTEGER8 },
        { MPI_TYPECLASS_INTEGER, 16, MPI_INTEGER16 },
        { MPI_TYPECLASS_REAL, 2, MPI_REAL2 }, { MPI_TYPECLASS_REAL, 4, MPI_REAL4 },
        { MPI_TYPECLASS_REAL, 8, MPI_REAL8 }, { MPI_TYPECLASS_REAL, 16, MPI_REAL16 },
        { MPI_TYPECLASS_COMPLEX, 4, MPI_COMPLEX4 }, { MPI_TYPECLASS_COMPLEX, 8, MPI_COMPLEX8 },
        { MPI_TYPECLASS_COMPLEX, 16, MPI_COMPLEX16 }, { MPI_TYPECLASS_COMPLEX, 32, MPI_COMPLEX32 },
    };
    if (!datatype) return MPI_ERR_ARG;
    for (size_t i = 0; i < sizeof(matches) / sizeof(matches[0]); i++)
        if (matches[i].typeclass == typeclass && matches[i].size == size) { *datatype = matches[i].type; return MPI_SUCCESS; }
    return MPI_ERR_ARG;
}
int MPI_Type_set_attr(MPI_Datatype datatype, int type_keyval, void *attribute_val) {
    return datatype == MPI_DATATYPE_NULL ? MPI_ERR_TYPE : attr_set(OBJ_TYPE, (intptr_t)datatype, type_keyval, attribute_val);
}
int MPI_Type_set_name(MPI_Datatype datatype, const char *type_name) {
    if (datatype == MPI_DATATYPE_NULL) return MPI_ERR_TYPE;
    return set_object_name(OBJ_TYPE, (intptr_t)datatype, type_name);
}
int MPI_Type_size(MPI_Datatype datatype, int *size) {
    MPI_Count n = 0;
    if (!size) return MPI_ERR_ARG;
    int err = type_size(datatype, &n);
    if (err == MPI_SUCCESS) *size = n > INT_MAX ? MPI_UNDEFINED : (int)n;
    return err;
}
int MPI_Type_size_c(MPI_Datatype datatype, MPI_Count *size) { return type_size(datatype, size); }
int MPI_Type_size_x(MPI_Datatype datatype, MPI_Count *size) { return type_size(datatype, size); }
int MPI_Type_vector(int count, int blocklength, int stride, MPI_Datatype oldtype, MPI_Datatype *newtype) { return type_vector(MPI_COMBINER_VECTOR, count, blocklength, stride, oldtype, newtype, 0); }
int MPI_Type_vector_c(MPI_Count count, MPI_Count blocklength, MPI_Count stride, MPI_Datatype oldtype, MPI_Datatype *newtype) { return type_vector(MPI_COMBINER_VECTOR, count, blocklength, stride, oldtype, newtype, 1); }

int MPI_Unpack(const void *inbuf, int insize, int *position, void *outbuf, int outcount, MPI_Datatype datatype, MPI_Comm comm) {
    return pack_int(0, outbuf, outcount, datatype, (void *)(uintptr_t)inbuf, insize, position, comm);
}
int MPI_Unpack_c(const void *inbuf, MPI_Count insize, MPI_Count *position, void *outbuf, MPI_Count outcount, MPI_Datatype datatype, MPI_Comm comm) {
    CHECK_COMM(comm);
    return pack_impl(0, 0, outbuf, outcount, datatype, (void *)(uintptr_t)inbuf, insize, position);
}
int MPI_Unpack_external(const char datarep[], const void *inbuf, MPI_Aint insize, MPI_Aint *position, void *outbuf, int outcount, MPI_Datatype datatype) {
    return pack_external_aint(0, datarep, outbuf, outcount, datatype, (void *)(uintptr_t)inbuf, insize, position);
}
int MPI_Unpack_external_c(const char datarep[], const void *inbuf, MPI_Count insize, MPI_Count *position, void *outbuf, MPI_Count outcount, MPI_Datatype datatype) {
    if (!datarep || strcmp(datarep, "external32") != 0) return MPI_ERR_ARG;
    return pack_impl(0, 1, outbuf, outcount, datatype, (void *)(uintptr_t)inbuf, insize, position);
}
int MPI_Unpublish_name(const char *service_name, MPI_Info info, const char *port_name) { return MPI_SUCCESS; }

int MPI_Wait(MPI_Request *request, MPI_Status *status) {
    if (!request) return MPI_ERR_ARG;
    if (greq_stale(*request)) return MPI_ERR_REQUEST;
    switch (request_state(*request)) {
    case REQ_INACTIVE: set_empty_status(status); return MPI_SUCCESS;
    case REQ_PENDING: return ERR_DEADLOCK;
    default: return request_result(request, status, 1);
    }
}
int MPI_Waitall(int count, MPI_Request array_of_requests[], MPI_Status array_of_statuses[]) {
    int err = requests_check(count, array_of_requests);
    if (err != MPI_SUCCESS) return err;
    for (int i = 0; i < count; i++) if (request_state(array_of_requests[i]) == REQ_PENDING) return ERR_DEADLOCK;
    if (count == 0) return MPI_SUCCESS;
    int *errs = (int *)malloc((size_t)count * sizeof(int));
    if (!errs) return MPI_ERR_NO_MEM;
    for (int i = 0; i < count; i++) errs[i] = MPI_Wait(&array_of_requests[i], status_at(array_of_statuses, i));
    err = multiple_result(count, errs, array_of_statuses);
    free(errs);
    return err;
}
int MPI_Waitany(int count, MPI_Request array_of_requests[], int *indx, MPI_Status *status) {
    int flag = 0;
    int err = MPI_Testany(count, array_of_requests, indx, &flag, status);
    return err != MPI_SUCCESS ? err : flag ? MPI_SUCCESS : ERR_DEADLOCK;
}
int MPI_Waitsome(int incount, MPI_Request array_of_requests[], int *outcount, int array_of_indices[], MPI_Status array_of_statuses[]) {
    int err = MPI_Testsome(incount, array_of_requests, outcount, array_of_indices, array_of_statuses);
    if (err == MPI_SUCCESS && outcount && *outcount == 0) return ERR_DEADLOCK;
    return err;
}

/* MPI Tools Interface (MPI_T_) */
int MPI_T_category_changed(int *update_number) { if(update_number)*update_number=0; return MPI_SUCCESS; }
int MPI_T_category_get_categories(int cat_index, int len, int indices[]) { return MPI_SUCCESS; }
int MPI_T_category_get_cvars(int cat_index, int len, int indices[]) { return MPI_SUCCESS; }
int MPI_T_category_get_events(int cat_index, int len, int indices[]) { return MPI_SUCCESS; }
int MPI_T_category_get_index(const char *name, int *cat_index) { if(cat_index)*cat_index=0; return MPI_SUCCESS; }
int MPI_T_category_get_info(int cat_index, char *name, int *name_len, char *desc, int *desc_len, int *num_cvars, int *num_pvars, int *num_categories) { return MPI_SUCCESS; }
int MPI_T_category_get_num(int *num_cat) { if(num_cat)*num_cat=0; return MPI_SUCCESS; }
int MPI_T_category_get_num_events(int cat_index, int *num_events) { if(num_events)*num_events=0; return MPI_SUCCESS; }
int MPI_T_category_get_pvars(int cat_index, int len, int indices[]) { return MPI_SUCCESS; }
int MPI_T_cvar_get_index(const char *name, int *cvar_index) { if(cvar_index)*cvar_index=0; return MPI_SUCCESS; }
int MPI_T_cvar_get_info(int cvar_index, char *name, int *name_len, int *verbosity, MPI_Datatype *datatype, MPI_T_enum *enumtype, char *desc, int *desc_len, int *bind, int *scope) { return MPI_SUCCESS; }
int MPI_T_cvar_get_num(int *num_cvar) { if(num_cvar)*num_cvar=0; return MPI_SUCCESS; }
int MPI_T_cvar_handle_alloc(int cvar_index, void *obj_handle, MPI_T_cvar_handle *handle, int *count) { if(handle)*handle=MPI_T_CVAR_HANDLE_NULL; if(count)*count=1; return MPI_SUCCESS; }
int MPI_T_cvar_handle_free(MPI_T_cvar_handle *handle) { if(handle)*handle=MPI_T_CVAR_HANDLE_NULL; return MPI_SUCCESS; }
int MPI_T_cvar_read(MPI_T_cvar_handle handle, void *buf) { return MPI_SUCCESS; }
int MPI_T_cvar_write(MPI_T_cvar_handle handle, const void *buf) { return MPI_SUCCESS; }
int MPI_T_enum_get_info(MPI_T_enum enumtype, int *num, char *name, int *name_len) { if(num)*num=0; return MPI_SUCCESS; }
int MPI_T_enum_get_item(MPI_T_enum enumtype, int index, int *value, char *name, int *name_len) { if(value)*value=0; return MPI_SUCCESS; }
int MPI_T_event_callback_get_info(MPI_T_event_registration event_registration, MPI_T_cb_safety cb_safety, MPI_Info *info_used) { if(info_used)*info_used=MPI_INFO_NULL; return MPI_SUCCESS; }
int MPI_T_event_callback_set_info(MPI_T_event_registration event_registration, MPI_T_cb_safety cb_safety, MPI_Info info) { return MPI_SUCCESS; }
int MPI_T_event_copy(MPI_T_event_instance event_instance, void *buffer) { return MPI_SUCCESS; }
int MPI_T_event_get_index(const char *name, int *event_index) { if(event_index)*event_index=0; return MPI_SUCCESS; }
int MPI_T_event_get_info(int event_index, char *name, int *name_len, int *verbosity, MPI_Datatype array_of_datatypes[], MPI_Aint array_of_displacements[], int *num_elements, MPI_T_enum *enumtype, MPI_Info *info, char *desc, int *desc_len, int *bind) { return MPI_SUCCESS; }
int MPI_T_event_get_num(int *num_events) { if(num_events)*num_events=0; return MPI_SUCCESS; }
int MPI_T_event_get_source(MPI_T_event_instance event_instance, int *source_index) { if(source_index)*source_index=0; return MPI_SUCCESS; }
int MPI_T_event_get_timestamp(MPI_T_event_instance event_instance, MPI_Count *event_timestamp) { if(event_timestamp)*event_timestamp=0; return MPI_SUCCESS; }
int MPI_T_event_handle_alloc(int event_index, void *obj_handle, MPI_Info info, MPI_T_event_registration *event_registration) { if(event_registration)*event_registration=0; return MPI_SUCCESS; }
int MPI_T_event_handle_free(MPI_T_event_registration event_registration, void *user_data, MPI_T_event_free_cb_function free_cb_function) { return MPI_SUCCESS; }
int MPI_T_event_handle_get_info(MPI_T_event_registration event_registration, MPI_Info *info_used) { if(info_used)*info_used=MPI_INFO_NULL; return MPI_SUCCESS; }
int MPI_T_event_handle_set_info(MPI_T_event_registration event_registration, MPI_Info info) { return MPI_SUCCESS; }
int MPI_T_event_read(MPI_T_event_instance event_instance, int element_index, void *buffer) { return MPI_SUCCESS; }
int MPI_T_event_register_callback(MPI_T_event_registration event_registration, MPI_T_cb_safety cb_safety, MPI_Info info, void *user_data, MPI_T_event_cb_function event_cb_function) { return MPI_SUCCESS; }
int MPI_T_event_set_dropped_handler(MPI_T_event_registration event_registration, MPI_T_event_dropped_cb_function dropped_cb_function) { return MPI_SUCCESS; }
int MPI_T_finalize(void) { return MPI_SUCCESS; }
int MPI_T_init_thread(int required, int *provided) { if(provided)*provided=required; return MPI_SUCCESS; }
int MPI_T_pvar_get_index(const char *name, int var_class, int *pvar_index) { if(pvar_index)*pvar_index=0; return MPI_SUCCESS; }
int MPI_T_pvar_get_info(int pvar_index, char *name, int *name_len, int *verbosity, int *var_class, MPI_Datatype *datatype, MPI_T_enum *enumtype, char *desc, int *desc_len, int *bind, int *readonly, int *continuous, int *atomic) { return MPI_SUCCESS; }
int MPI_T_pvar_get_num(int *num_pvar) { if(num_pvar)*num_pvar=0; return MPI_SUCCESS; }
int MPI_T_pvar_handle_alloc(MPI_T_pvar_session pe_session, int pvar_index, void *obj_handle, MPI_T_pvar_handle *handle, int *count) { if(count)*count=1; return MPI_SUCCESS; }
int MPI_T_pvar_handle_free(MPI_T_pvar_session pe_session, MPI_T_pvar_handle *handle) { if(handle)*handle=MPI_T_PVAR_HANDLE_NULL; return MPI_SUCCESS; }
int MPI_T_pvar_readreset(MPI_T_pvar_session pe_session, MPI_T_pvar_handle handle, void *buf) { return MPI_SUCCESS; }
int MPI_T_pvar_read(MPI_T_pvar_session pe_session, MPI_T_pvar_handle handle, void *buf) { return MPI_SUCCESS; }
int MPI_T_pvar_reset(MPI_T_pvar_session pe_session, MPI_T_pvar_handle handle) { return MPI_SUCCESS; }
int MPI_T_pvar_session_create(MPI_T_pvar_session *pe_session) { if(pe_session)*pe_session=MPI_T_PVAR_SESSION_NULL; return MPI_SUCCESS; }
int MPI_T_pvar_session_free(MPI_T_pvar_session *pe_session) { if(pe_session)*pe_session=MPI_T_PVAR_SESSION_NULL; return MPI_SUCCESS; }
int MPI_T_pvar_start(MPI_T_pvar_session pe_session, MPI_T_pvar_handle handle) { return MPI_SUCCESS; }
int MPI_T_pvar_stop(MPI_T_pvar_session pe_session, MPI_T_pvar_handle handle) { return MPI_SUCCESS; }
int MPI_T_pvar_write(MPI_T_pvar_session pe_session, MPI_T_pvar_handle handle, const void *buf) { return MPI_SUCCESS; }
int MPI_T_source_get_info(int source_index, char *name, int *name_len, char *desc, int *desc_len, MPI_T_source_order *ordering, MPI_Count *ticks_per_second, MPI_Count *max_ticks, MPI_Info *info) { return MPI_SUCCESS; }
int MPI_T_source_get_num(int *num_sources) { if(num_sources)*num_sources=0; return MPI_SUCCESS; }
int MPI_T_source_get_timestamp(int source_index, MPI_Count *timestamp) { return MPI_SUCCESS; }


/* MPI Windows */
/* MPI_Win_allocate and MPI_Win_allocate_shared: the window owns its memory. */
static int win_allocate(int flavor, MPI_Aint size, MPI_Aint disp_unit, MPI_Comm comm, void *baseptr, MPI_Win *win) {
    CHECK_COMM(comm);
    if (!win || !baseptr) return MPI_ERR_ARG;
    if (size < 0) return MPI_ERR_SIZE;
    void *mem = size > 0 ? calloc(1, (size_t)size) : NULL;
    if (size > 0 && !mem) return MPI_ERR_NO_MEM;
    int err = win_new(flavor, mem, size, disp_unit, mem, win);
    if (err != MPI_SUCCESS) { free(mem); return err; }
    *(void **)baseptr = mem;
    return MPI_SUCCESS;
}
int MPI_Win_allocate_c(MPI_Aint size, MPI_Aint disp_unit, MPI_Info info, MPI_Comm comm, void *baseptr, MPI_Win *win) {
    return win_allocate(MPI_WIN_FLAVOR_ALLOCATE, size, disp_unit, comm, baseptr, win);
}
int MPI_Win_allocate(MPI_Aint size, int disp_unit, MPI_Info info, MPI_Comm comm, void *baseptr, MPI_Win *win) { return MPI_Win_allocate_c(size, disp_unit, info, comm, baseptr, win); }
int MPI_Win_allocate_shared_c(MPI_Aint size, MPI_Aint disp_unit, MPI_Info info, MPI_Comm comm, void *baseptr, MPI_Win *win) { return win_allocate(MPI_WIN_FLAVOR_SHARED, size, disp_unit, comm, baseptr, win); }
int MPI_Win_allocate_shared(MPI_Aint size, int disp_unit, MPI_Info info, MPI_Comm comm, void *baseptr, MPI_Win *win) { return win_allocate(MPI_WIN_FLAVOR_SHARED, size, disp_unit, comm, baseptr, win); }
int MPI_Win_attach(MPI_Win win, void *base, MPI_Aint size) {
    struct win *w = win_get(win);
    if (!w) return MPI_ERR_WIN;
    if (w->flavor != MPI_WIN_FLAVOR_DYNAMIC) return MPI_ERR_RMA_FLAVOR;
    if (size < 0) return MPI_ERR_SIZE;
    if (grow_array((void **)&w->regions, &w->regions_cap, w->nregions + 1, sizeof(*w->regions)) != MPI_SUCCESS) return MPI_ERR_NO_MEM;
    w->regions[w->nregions++] = (struct win_region){ (char *)base, size };
    return MPI_SUCCESS;
}
int MPI_Win_call_errhandler(MPI_Win win, int errorcode) { CHECK_WIN(win); return errhandler_call(OBJ_WIN, (intptr_t)win, errorcode); }
int MPI_Win_complete(MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_create_c(void *base, MPI_Aint size, MPI_Aint disp_unit, MPI_Info info, MPI_Comm comm, MPI_Win *win) { CHECK_COMM(comm); return win_new(MPI_WIN_FLAVOR_CREATE, base, size, disp_unit, NULL, win); }
int MPI_Win_create_dynamic(MPI_Info info, MPI_Comm comm, MPI_Win *win) { CHECK_COMM(comm); return win_new(MPI_WIN_FLAVOR_DYNAMIC, NULL, 0, 1, NULL, win); }
int MPI_Win_create(void *base, MPI_Aint size, int disp_unit, MPI_Info info, MPI_Comm comm, MPI_Win *win) { CHECK_COMM(comm); return win_new(MPI_WIN_FLAVOR_CREATE, base, size, disp_unit, NULL, win); }
int MPI_Win_create_errhandler(MPI_Win_errhandler_function *win_errhandler_fn, MPI_Errhandler *errhandler) { return errhandler_create(OBJ_WIN, (void (*)(void))win_errhandler_fn, errhandler); }
int MPI_Win_create_keyval(MPI_Win_copy_attr_function *win_copy_attr_fn, MPI_Win_delete_attr_function *win_delete_attr_fn, int *win_keyval, void *extra_state) {
    if (!win_keyval) return MPI_ERR_ARG;
    struct keyval *kv = keyval_create(OBJ_WIN, win_keyval, extra_state);
    if (!kv) return MPI_ERR_NO_MEM;
    /* Windows cannot be duplicated, so the copy callback never runs. */
    kv->copy = win_copy_attr_fn == MPI_WIN_NULL_COPY_FN ? COPY_NONE
             : win_copy_attr_fn == MPI_WIN_DUP_FN       ? COPY_VALUE : COPY_CALL;
    kv->copy_fn.win = win_copy_attr_fn;
    kv->delete_fn.win = win_delete_attr_fn;
    return MPI_SUCCESS;
}
int MPI_Win_delete_attr(MPI_Win win, int win_keyval) {
    CHECK_WIN(win);
    if (!keyval_lookup(OBJ_WIN, win_keyval)) return MPI_ERR_KEYVAL;
    return attr_delete(OBJ_WIN, (intptr_t)win, win_keyval);
}
int MPI_Win_detach(MPI_Win win, const void *base) {
    struct win *w = win_get(win);
    if (!w) return MPI_ERR_WIN;
    if (w->flavor != MPI_WIN_FLAVOR_DYNAMIC) return MPI_ERR_RMA_FLAVOR;
    /* base must be the start of a region attached and not yet detached (Section 12.2.4). */
    for (int i = w->nregions - 1; i >= 0; i--)
        if (w->regions[i].base == (const char *)base) { w->regions[i] = w->regions[--w->nregions]; return MPI_SUCCESS; }
    return MPI_ERR_RMA_ATTACH;
}
int MPI_Win_fence(int assert, MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_flush_all(MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_flush_local_all(MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_flush_local(int rank, MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_flush(int rank, MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_free(MPI_Win *win) {
    if (!win) return MPI_ERR_ARG;
    CHECK_WIN(*win);
    /* If a delete callback fails, the window is not freed. */
    int err = attr_delete_all(OBJ_WIN, (intptr_t)*win);
    if (err != MPI_SUCCESS) return err;
    drop_object_name(OBJ_WIN, (intptr_t)*win);
    errhandler_detach(OBJ_WIN, (intptr_t)*win);
    struct win *w = win_get(*win);
    free(w->owned);
    free(w->regions);
    free(w);
    wins[(intptr_t)*win - HANDLE_OFFSET] = NULL;
    *win = MPI_WIN_NULL;
    return MPI_SUCCESS;
}
int MPI_Win_free_keyval(int *win_keyval) { return keyval_free(OBJ_WIN, win_keyval); }
int MPI_Win_get_attr(MPI_Win win, int win_keyval, void *attribute_val, int *flag) {
    struct win *w = win_get(win);
    if (!w) return MPI_ERR_WIN;
    if (!attribute_val || !flag) return MPI_ERR_ARG;
    /* The predefined window attributes (Section 12.2.6): MPI_WIN_BASE is the base address
     * itself, the others are pointers to their values. */
    void *value = win_keyval == MPI_WIN_BASE          ? (void *)w->base
                : win_keyval == MPI_WIN_SIZE          ? (void *)&w->size
                : win_keyval == MPI_WIN_DISP_UNIT     ? (void *)&w->disp_unit
                : win_keyval == MPI_WIN_CREATE_FLAVOR ? (void *)&w->flavor
                : win_keyval == MPI_WIN_MODEL         ? (void *)&w->model : NULL;
    if (win_keyval >= MPI_WIN_BASE && win_keyval <= MPI_WIN_MODEL) { *(void **)attribute_val = value; *flag = 1; return MPI_SUCCESS; }
    return attr_get(OBJ_WIN, (intptr_t)win, win_keyval, attribute_val, flag);
}
int MPI_Win_get_errhandler(MPI_Win win, MPI_Errhandler *errhandler) { CHECK_WIN(win); return errhandler_get(OBJ_WIN, (intptr_t)win, errhandler); }
int MPI_Win_get_group(MPI_Win win, MPI_Group *group) { CHECK_WIN(win); if (!group) return MPI_ERR_ARG; *group = group_of_size(1); return MPI_SUCCESS; }
int MPI_Win_get_info(MPI_Win win, MPI_Info *info_used) { CHECK_WIN(win); return no_hints_in_use(info_used); }
int MPI_Win_get_name(MPI_Win win, char *win_name, int *resultlen) {
    return get_object_name(OBJ_WIN, (intptr_t)win, win == MPI_WIN_NULL ? "MPI_WIN_NULL" : "", win_name, resultlen);
}
int MPI_Win_lock_all(int assert, MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_lock(int lock_type, int rank, int assert, MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_post(MPI_Group group, int assert, MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_set_attr(MPI_Win win, int win_keyval, void *attribute_val) {
    CHECK_WIN(win);
    return attr_set(OBJ_WIN, (intptr_t)win, win_keyval, attribute_val);
}
int MPI_Win_set_errhandler(MPI_Win win, MPI_Errhandler errhandler) { CHECK_WIN(win); return errhandler_set(OBJ_WIN, (intptr_t)win, errhandler); }
int MPI_Win_set_info(MPI_Win win, MPI_Info info) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_set_name(MPI_Win win, const char *win_name) {
    CHECK_WIN(win);
    return set_object_name(OBJ_WIN, (intptr_t)win, win_name);
}
int MPI_Win_shared_query_c(MPI_Win win, int rank, MPI_Aint *size, MPI_Aint *disp_unit, void *baseptr) {
    struct win *w = win_get(win);
    if (!w) return MPI_ERR_WIN;
    if (rank != 0 && rank != MPI_PROC_NULL) return MPI_ERR_RANK;
    if (!size || !disp_unit || !baseptr) return MPI_ERR_ARG;
    /* The one process reaches all window memory by load and store. A dynamic window has
     * no memory of its own (Section 12.2.3). */
    int dynamic = w->flavor == MPI_WIN_FLAVOR_DYNAMIC;
    *size = dynamic ? 0 : w->size;
    *disp_unit = w->disp_unit;
    *(void **)baseptr = dynamic ? NULL : w->base;
    return MPI_SUCCESS;
}
int MPI_Win_shared_query(MPI_Win win, int rank, MPI_Aint *size, int *disp_unit, void *baseptr) {
    struct win *w = win_get(win);
    if (!w) return MPI_ERR_WIN;
    if (rank != 0 && rank != MPI_PROC_NULL) return MPI_ERR_RANK;
    if (!size || !disp_unit || !baseptr) return MPI_ERR_ARG;
    /* The one process reaches all window memory by load and store. A dynamic window has
     * no memory of its own (Section 12.2.3). */
    int dynamic = w->flavor == MPI_WIN_FLAVOR_DYNAMIC;
    *size = dynamic ? 0 : w->size;
    *disp_unit = w->disp_unit;
    *(void **)baseptr = dynamic ? NULL : w->base;
    return MPI_SUCCESS;
}
int MPI_Win_start(MPI_Group group, int assert, MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_sync(MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_test(MPI_Win win, int *flag) { CHECK_WIN(win); if (!flag) return MPI_ERR_ARG; *flag = 1; return MPI_SUCCESS; }
int MPI_Win_unlock_all(MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_unlock(int rank, MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }
int MPI_Win_wait(MPI_Win win) { CHECK_WIN(win); return MPI_SUCCESS; }


MPI_Aint MPI_Aint_add(MPI_Aint base, MPI_Aint disp) { return base + disp; }
MPI_Aint MPI_Aint_diff(MPI_Aint addr1, MPI_Aint addr2) { return addr1 - addr2; }
double MPI_Wtick(void) { return 0.000001; }
double MPI_Wtime(void) { struct timeval tv; gettimeofday(&tv, NULL); return (double)tv.tv_sec + (double)tv.tv_usec / 1000000.0; }

MPI_Comm MPI_Comm_fromint(int comm) { return (MPI_Comm)(intptr_t)comm; }
int MPI_Comm_toint(MPI_Comm comm) { return (int)(intptr_t)comm; }
MPI_Errhandler MPI_Errhandler_fromint(int errhandler) { return (MPI_Errhandler)(intptr_t)errhandler; }
int MPI_Errhandler_toint(MPI_Errhandler errhandler) { return (int)(intptr_t)errhandler; }
MPI_File MPI_File_fromint(int file) { return (MPI_File)(intptr_t)file; }
int MPI_File_toint(MPI_File file) { return (int)(intptr_t)file; }
MPI_Group MPI_Group_fromint(int group) { return (MPI_Group)(intptr_t)group; }
int MPI_Group_toint(MPI_Group group) { return (int)(intptr_t)group; }
MPI_Info MPI_Info_fromint(int info) { return (MPI_Info)(intptr_t)info; }
int MPI_Info_toint(MPI_Info info) { return (int)(intptr_t)info; }
MPI_Message MPI_Message_fromint(int message) { return (MPI_Message)(intptr_t)message; }
int MPI_Message_toint(MPI_Message message) { return (int)(intptr_t)message; }
MPI_Op MPI_Op_fromint(int op) { return (MPI_Op)(intptr_t)op; }
int MPI_Op_toint(MPI_Op op) { return (int)(intptr_t)op; }
MPI_Request MPI_Request_fromint(int request) { return (MPI_Request)(intptr_t)request; }
int MPI_Request_toint(MPI_Request request) { return (int)(intptr_t)request; }
MPI_Session MPI_Session_fromint(int session) { return (MPI_Session)(intptr_t)session; }
int MPI_Session_toint(MPI_Session session) { return (int)(intptr_t)session; }
MPI_Datatype MPI_Type_fromint(int datatype) { return (MPI_Datatype)(intptr_t)datatype; }
int MPI_Type_toint(MPI_Datatype datatype) { return (int)(intptr_t)datatype; }
MPI_Win MPI_Win_fromint(int win) { return (MPI_Win)(intptr_t)win; }
int MPI_Win_toint(MPI_Win win) { return (int)(intptr_t)win; }


/* =========================================================================
 * PMPI Wrappers (Direct 1:1 forwarders to MPI_)
 * ========================================================================= */

int PMPI_Abi_get_fortran_booleans(int logical_size, void *logical_true, void *logical_false, int *is_set) { return MPI_Abi_get_fortran_booleans(logical_size, logical_true, logical_false, is_set); }
int PMPI_Abi_get_fortran_info(MPI_Info *info) { return MPI_Abi_get_fortran_info(info); }
int PMPI_Abi_get_info(MPI_Info *info) { return MPI_Abi_get_info(info); }
int PMPI_Abi_get_version(int *abi_major, int *abi_minor) { return MPI_Abi_get_version(abi_major, abi_minor); }
int PMPI_Abi_set_fortran_booleans(int logical_size, void *logical_true, void *logical_false) { return MPI_Abi_set_fortran_booleans(logical_size, logical_true, logical_false); }
int PMPI_Abi_set_fortran_info(MPI_Info info) { return MPI_Abi_set_fortran_info(info); }
int PMPI_Abort(MPI_Comm comm, int errorcode) { return MPI_Abort(comm, errorcode); }
int PMPI_Accumulate(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win) { return MPI_Accumulate(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, op, win); }
int PMPI_Accumulate_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win) { return MPI_Accumulate_c(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, op, win); }
int PMPI_Add_error_class(int *errorclass) { return MPI_Add_error_class(errorclass); }
int PMPI_Add_error_code(int errorclass, int *errorcode) { return MPI_Add_error_code(errorclass, errorcode); }
int PMPI_Add_error_string(int errorcode, const char *string) { return MPI_Add_error_string(errorcode, string); }

int PMPI_Allgather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Allgather(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int PMPI_Allgather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Allgather_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int PMPI_Allgather_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Allgather_init(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }
int PMPI_Allgather_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Allgather_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }

int PMPI_Allgatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Allgatherv(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm); }
int PMPI_Allgatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Allgatherv_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm); }
int PMPI_Allgatherv_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Allgatherv_init(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm, info, request); }
int PMPI_Allgatherv_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Allgatherv_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm, info, request); }

int PMPI_Alloc_mem(MPI_Aint size, MPI_Info info, void *baseptr) { return MPI_Alloc_mem(size, info, baseptr); }

int PMPI_Allreduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Allreduce(sendbuf, recvbuf, count, datatype, op, comm); }
int PMPI_Allreduce_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Allreduce_c(sendbuf, recvbuf, count, datatype, op, comm); }
int PMPI_Allreduce_init(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Allreduce_init(sendbuf, recvbuf, count, datatype, op, comm, info, request); }
int PMPI_Allreduce_init_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Allreduce_init_c(sendbuf, recvbuf, count, datatype, op, comm, info, request); }

int PMPI_Alltoall(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Alltoall(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int PMPI_Alltoall_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Alltoall_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int PMPI_Alltoall_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Alltoall_init(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }
int PMPI_Alltoall_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Alltoall_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }

int PMPI_Alltoallv(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Alltoallv(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm); }
int PMPI_Alltoallv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Alltoallv_c(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm); }
int PMPI_Alltoallv_init(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Alltoallv_init(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm, info, request); }
int PMPI_Alltoallv_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Alltoallv_init_c(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm, info, request); }

int PMPI_Alltoallw(const void *sendbuf, const int sendcounts[], const int sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const int rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm) { return MPI_Alltoallw(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm); }
int PMPI_Alltoallw_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm) { return MPI_Alltoallw_c(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm); }
int PMPI_Alltoallw_init(const void *sendbuf, const int sendcounts[], const int sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const int rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Alltoallw_init(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm, info, request); }
int PMPI_Alltoallw_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Alltoallw_init_c(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm, info, request); }

int PMPI_Attr_delete(MPI_Comm comm, int keyval) { return MPI_Attr_delete(comm, keyval); }
int PMPI_Attr_get(MPI_Comm comm, int keyval, void *attribute_val, int *flag) { return MPI_Attr_get(comm, keyval, attribute_val, flag); }
int PMPI_Attr_put(MPI_Comm comm, int keyval, void *attribute_val) { return MPI_Attr_put(comm, keyval, attribute_val); }

int PMPI_Barrier(MPI_Comm comm) { return MPI_Barrier(comm); }
int PMPI_Barrier_init(MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Barrier_init(comm, info, request); }

int PMPI_Bcast(void *buffer, int count, MPI_Datatype datatype, int root, MPI_Comm comm) { return MPI_Bcast(buffer, count, datatype, root, comm); }
int PMPI_Bcast_c(void *buffer, MPI_Count count, MPI_Datatype datatype, int root, MPI_Comm comm) { return MPI_Bcast_c(buffer, count, datatype, root, comm); }
int PMPI_Bcast_init(void *buffer, int count, MPI_Datatype datatype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Bcast_init(buffer, count, datatype, root, comm, info, request); }
int PMPI_Bcast_init_c(void *buffer, MPI_Count count, MPI_Datatype datatype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Bcast_init_c(buffer, count, datatype, root, comm, info, request); }

int PMPI_Bsend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Bsend(buf, count, datatype, dest, tag, comm); }
int PMPI_Bsend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Bsend_c(buf, count, datatype, dest, tag, comm); }
int PMPI_Bsend_init(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Bsend_init(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Bsend_init_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Bsend_init_c(buf, count, datatype, dest, tag, comm, request); }

int PMPI_Buffer_attach(void *buffer, int size) { return MPI_Buffer_attach(buffer, size); }
int PMPI_Buffer_attach_c(void *buffer, MPI_Count size) { return MPI_Buffer_attach_c(buffer, size); }
int PMPI_Buffer_detach(void *buffer_addr, int *size) { return MPI_Buffer_detach(buffer_addr, size); }
int PMPI_Buffer_detach_c(void *buffer_addr, MPI_Count *size) { return MPI_Buffer_detach_c(buffer_addr, size); }
int PMPI_Buffer_flush(void) { return MPI_Buffer_flush(); }
int PMPI_Buffer_iflush(MPI_Request *request) { return MPI_Buffer_iflush(request); }
int PMPI_Cancel(MPI_Request *request) { return MPI_Cancel(request); }

int PMPI_Cart_coords(MPI_Comm comm, int rank, int maxdims, int coords[]) { return MPI_Cart_coords(comm, rank, maxdims, coords); }
int PMPI_Cart_create(MPI_Comm comm_old, int ndims, const int dims[], const int periods[], int reorder, MPI_Comm *comm_cart) { return MPI_Cart_create(comm_old, ndims, dims, periods, reorder, comm_cart); }
int PMPI_Cart_get(MPI_Comm comm, int maxdims, int dims[], int periods[], int coords[]) { return MPI_Cart_get(comm, maxdims, dims, periods, coords); }
int PMPI_Cart_map(MPI_Comm comm, int ndims, const int dims[], const int periods[], int *newrank) { return MPI_Cart_map(comm, ndims, dims, periods, newrank); }
int PMPI_Cart_rank(MPI_Comm comm, const int coords[], int *rank) { return MPI_Cart_rank(comm, coords, rank); }
int PMPI_Cart_shift(MPI_Comm comm, int direction, int disp, int *rank_source, int *rank_dest) { return MPI_Cart_shift(comm, direction, disp, rank_source, rank_dest); }
int PMPI_Cart_sub(MPI_Comm comm, const int remain_dims[], MPI_Comm *newcomm) { return MPI_Cart_sub(comm, remain_dims, newcomm); }
int PMPI_Cartdim_get(MPI_Comm comm, int *ndims) { return MPI_Cartdim_get(comm, ndims); }

int PMPI_Close_port(const char *port_name) { return MPI_Close_port(port_name); }
int PMPI_Comm_accept(const char *port_name, MPI_Info info, int root, MPI_Comm comm, MPI_Comm *newcomm) { return MPI_Comm_accept(port_name, info, root, comm, newcomm); }
int PMPI_Comm_attach_buffer(MPI_Comm comm, void *buffer, int size) { return MPI_Comm_attach_buffer(comm, buffer, size); }
int PMPI_Comm_attach_buffer_c(MPI_Comm comm, void *buffer, MPI_Count size) { return MPI_Comm_attach_buffer_c(comm, buffer, size); }
int PMPI_Comm_call_errhandler(MPI_Comm comm, int errorcode) { return MPI_Comm_call_errhandler(comm, errorcode); }
int PMPI_Comm_compare(MPI_Comm comm1, MPI_Comm comm2, int *result) { return MPI_Comm_compare(comm1, comm2, result); }
int PMPI_Comm_connect(const char *port_name, MPI_Info info, int root, MPI_Comm comm, MPI_Comm *newcomm) { return MPI_Comm_connect(port_name, info, root, comm, newcomm); }
int PMPI_Comm_create(MPI_Comm comm, MPI_Group group, MPI_Comm *newcomm) { return MPI_Comm_create(comm, group, newcomm); }
int PMPI_Comm_create_errhandler(MPI_Comm_errhandler_function *comm_errhandler_fn, MPI_Errhandler *errhandler) { return MPI_Comm_create_errhandler(comm_errhandler_fn, errhandler); }
int PMPI_Comm_create_from_group(MPI_Group group, const char *stringtag, MPI_Info info, MPI_Errhandler errhandler, MPI_Comm *newcomm) { return MPI_Comm_create_from_group(group, stringtag, info, errhandler, newcomm); }
int PMPI_Comm_create_group(MPI_Comm comm, MPI_Group group, int tag, MPI_Comm *newcomm) { return MPI_Comm_create_group(comm, group, tag, newcomm); }
int PMPI_Comm_create_keyval(MPI_Comm_copy_attr_function *comm_copy_attr_fn, MPI_Comm_delete_attr_function *comm_delete_attr_fn, int *comm_keyval, void *extra_state) { return MPI_Comm_create_keyval(comm_copy_attr_fn, comm_delete_attr_fn, comm_keyval, extra_state); }
int PMPI_Comm_delete_attr(MPI_Comm comm, int comm_keyval) { return MPI_Comm_delete_attr(comm, comm_keyval); }
int PMPI_Comm_detach_buffer(MPI_Comm comm, void *buffer_addr, int *size) { return MPI_Comm_detach_buffer(comm, buffer_addr, size); }
int PMPI_Comm_detach_buffer_c(MPI_Comm comm, void *buffer_addr, MPI_Count *size) { return MPI_Comm_detach_buffer_c(comm, buffer_addr, size); }
int PMPI_Comm_disconnect(MPI_Comm *comm) { return MPI_Comm_disconnect(comm); }
int PMPI_Comm_dup(MPI_Comm comm, MPI_Comm *newcomm) { return MPI_Comm_dup(comm, newcomm); }
int PMPI_Comm_dup_with_info(MPI_Comm comm, MPI_Info info, MPI_Comm *newcomm) { return MPI_Comm_dup_with_info(comm, info, newcomm); }
int PMPI_Comm_flush_buffer(MPI_Comm comm) { return MPI_Comm_flush_buffer(comm); }
int PMPI_Comm_free(MPI_Comm *comm) { return MPI_Comm_free(comm); }
int PMPI_Comm_free_keyval(int *comm_keyval) { return MPI_Comm_free_keyval(comm_keyval); }
int PMPI_Comm_get_attr(MPI_Comm comm, int comm_keyval, void *attribute_val, int *flag) { return MPI_Comm_get_attr(comm, comm_keyval, attribute_val, flag); }
int PMPI_Comm_get_errhandler(MPI_Comm comm, MPI_Errhandler *errhandler) { return MPI_Comm_get_errhandler(comm, errhandler); }
int PMPI_Comm_get_info(MPI_Comm comm, MPI_Info *info_used) { return MPI_Comm_get_info(comm, info_used); }
int PMPI_Comm_get_name(MPI_Comm comm, char *comm_name, int *resultlen) { return MPI_Comm_get_name(comm, comm_name, resultlen); }
int PMPI_Comm_get_parent(MPI_Comm *parent) { return MPI_Comm_get_parent(parent); }
int PMPI_Comm_group(MPI_Comm comm, MPI_Group *group) { return MPI_Comm_group(comm, group); }
int PMPI_Comm_idup(MPI_Comm comm, MPI_Comm *newcomm, MPI_Request *request) { return MPI_Comm_idup(comm, newcomm, request); }
int PMPI_Comm_idup_with_info(MPI_Comm comm, MPI_Info info, MPI_Comm *newcomm, MPI_Request *request) { return MPI_Comm_idup_with_info(comm, info, newcomm, request); }
int PMPI_Comm_iflush_buffer(MPI_Comm comm, MPI_Request *request) { return MPI_Comm_iflush_buffer(comm, request); }
int PMPI_Comm_join(int fd, MPI_Comm *intercomm) { return MPI_Comm_join(fd, intercomm); }
int PMPI_Comm_rank(MPI_Comm comm, int *rank) { return MPI_Comm_rank(comm, rank); }
int PMPI_Comm_remote_group(MPI_Comm comm, MPI_Group *group) { return MPI_Comm_remote_group(comm, group); }
int PMPI_Comm_remote_size(MPI_Comm comm, int *size) { return MPI_Comm_remote_size(comm, size); }
int PMPI_Comm_set_attr(MPI_Comm comm, int comm_keyval, void *attribute_val) { return MPI_Comm_set_attr(comm, comm_keyval, attribute_val); }
int PMPI_Comm_set_errhandler(MPI_Comm comm, MPI_Errhandler errhandler) { return MPI_Comm_set_errhandler(comm, errhandler); }
int PMPI_Comm_set_info(MPI_Comm comm, MPI_Info info) { return MPI_Comm_set_info(comm, info); }
int PMPI_Comm_set_name(MPI_Comm comm, const char *comm_name) { return MPI_Comm_set_name(comm, comm_name); }
int PMPI_Comm_size(MPI_Comm comm, int *size) { return MPI_Comm_size(comm, size); }
int PMPI_Comm_spawn(const char *command, char *argv[], int maxprocs, MPI_Info info, int root, MPI_Comm comm, MPI_Comm *intercomm, int array_of_errcodes[]) { return MPI_Comm_spawn(command, argv, maxprocs, info, root, comm, intercomm, array_of_errcodes); }
int PMPI_Comm_spawn_multiple(int count, char *array_of_commands[], char **array_of_argv[], const int array_of_maxprocs[], const MPI_Info array_of_info[], int root, MPI_Comm comm, MPI_Comm *intercomm, int array_of_errcodes[]) { return MPI_Comm_spawn_multiple(count, array_of_commands, array_of_argv, array_of_maxprocs, array_of_info, root, comm, intercomm, array_of_errcodes); }
int PMPI_Comm_split(MPI_Comm comm, int color, int key, MPI_Comm *newcomm) { return MPI_Comm_split(comm, color, key, newcomm); }
int PMPI_Comm_split_type(MPI_Comm comm, int split_type, int key, MPI_Info info, MPI_Comm *newcomm) { return MPI_Comm_split_type(comm, split_type, key, info, newcomm); }
int PMPI_Comm_test_inter(MPI_Comm comm, int *flag) { return MPI_Comm_test_inter(comm, flag); }

int PMPI_Compare_and_swap(const void *origin_addr, const void *compare_addr, void *result_addr, MPI_Datatype datatype, int target_rank, MPI_Aint target_disp, MPI_Win win) { return MPI_Compare_and_swap(origin_addr, compare_addr, result_addr, datatype, target_rank, target_disp, win); }
int PMPI_Dims_create(int nnodes, int ndims, int dims[]) { return MPI_Dims_create(nnodes, ndims, dims); }

int PMPI_Dist_graph_create(MPI_Comm comm_old, int n, const int sources[], const int degrees[], const int destinations[], const int weights[], MPI_Info info, int reorder, MPI_Comm *comm_dist_graph) { return MPI_Dist_graph_create(comm_old, n, sources, degrees, destinations, weights, info, reorder, comm_dist_graph); }
int PMPI_Dist_graph_create_adjacent(MPI_Comm comm_old, int indegree, const int sources[], const int sourceweights[], int outdegree, const int destinations[], const int destweights[], MPI_Info info, int reorder, MPI_Comm *comm_dist_graph) { return MPI_Dist_graph_create_adjacent(comm_old, indegree, sources, sourceweights, outdegree, destinations, destweights, info, reorder, comm_dist_graph); }
int PMPI_Dist_graph_neighbors(MPI_Comm comm, int maxindegree, int sources[], int sourceweights[], int maxoutdegree, int destinations[], int destweights[]) { return MPI_Dist_graph_neighbors(comm, maxindegree, sources, sourceweights, maxoutdegree, destinations, destweights); }
int PMPI_Dist_graph_neighbors_count(MPI_Comm comm, int *indegree, int *outdegree, int *weighted) { return MPI_Dist_graph_neighbors_count(comm, indegree, outdegree, weighted); }

int PMPI_Errhandler_free(MPI_Errhandler *errhandler) { return MPI_Errhandler_free(errhandler); }
int PMPI_Error_class(int errorcode, int *errorclass) { return MPI_Error_class(errorcode, errorclass); }
int PMPI_Error_string(int errorcode, char *string, int *resultlen) { return MPI_Error_string(errorcode, string, resultlen); }

int PMPI_Exscan(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Exscan(sendbuf, recvbuf, count, datatype, op, comm); }
int PMPI_Exscan_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Exscan_c(sendbuf, recvbuf, count, datatype, op, comm); }
int PMPI_Exscan_init(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Exscan_init(sendbuf, recvbuf, count, datatype, op, comm, info, request); }
int PMPI_Exscan_init_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Exscan_init_c(sendbuf, recvbuf, count, datatype, op, comm, info, request); }

int PMPI_Fetch_and_op(const void *origin_addr, void *result_addr, MPI_Datatype datatype, int target_rank, MPI_Aint target_disp, MPI_Op op, MPI_Win win) { return MPI_Fetch_and_op(origin_addr, result_addr, datatype, target_rank, target_disp, op, win); }

int PMPI_File_call_errhandler(MPI_File fh, int errorcode) { return MPI_File_call_errhandler(fh, errorcode); }
int PMPI_File_close(MPI_File *fh) { return MPI_File_close(fh); }
int PMPI_File_create_errhandler(MPI_File_errhandler_function *file_errhandler_fn, MPI_Errhandler *errhandler) { return MPI_File_create_errhandler(file_errhandler_fn, errhandler); }
int PMPI_File_delete(const char *filename, MPI_Info info) { return MPI_File_delete(filename, info); }
int PMPI_File_get_amode(MPI_File fh, int *amode) { return MPI_File_get_amode(fh, amode); }
int PMPI_File_get_atomicity(MPI_File fh, int *flag) { return MPI_File_get_atomicity(fh, flag); }
int PMPI_File_get_byte_offset(MPI_File fh, MPI_Offset offset, MPI_Offset *disp) { return MPI_File_get_byte_offset(fh, offset, disp); }
int PMPI_File_get_errhandler(MPI_File file, MPI_Errhandler *errhandler) { return MPI_File_get_errhandler(file, errhandler); }
int PMPI_File_get_group(MPI_File fh, MPI_Group *group) { return MPI_File_get_group(fh, group); }
int PMPI_File_get_info(MPI_File fh, MPI_Info *info_used) { return MPI_File_get_info(fh, info_used); }
int PMPI_File_get_position(MPI_File fh, MPI_Offset *offset) { return MPI_File_get_position(fh, offset); }
int PMPI_File_get_position_shared(MPI_File fh, MPI_Offset *offset) { return MPI_File_get_position_shared(fh, offset); }
int PMPI_File_get_size(MPI_File fh, MPI_Offset *size) { return MPI_File_get_size(fh, size); }
int PMPI_File_get_type_extent(MPI_File fh, MPI_Datatype datatype, MPI_Aint *extent) { return MPI_File_get_type_extent(fh, datatype, extent); }
int PMPI_File_get_type_extent_c(MPI_File fh, MPI_Datatype datatype, MPI_Count *extent) { return MPI_File_get_type_extent_c(fh, datatype, extent); }
int PMPI_File_get_view(MPI_File fh, MPI_Offset *disp, MPI_Datatype *etype, MPI_Datatype *filetype, char *datarep) { return MPI_File_get_view(fh, disp, etype, filetype, datarep); }
int PMPI_File_iread(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread(fh, buf, count, datatype, request); }
int PMPI_File_iread_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread_c(fh, buf, count, datatype, request); }
int PMPI_File_iread_all(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread_all(fh, buf, count, datatype, request); }
int PMPI_File_iread_all_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread_all_c(fh, buf, count, datatype, request); }
int PMPI_File_iread_at(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread_at(fh, offset, buf, count, datatype, request); }
int PMPI_File_iread_at_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread_at_c(fh, offset, buf, count, datatype, request); }
int PMPI_File_iread_at_all(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread_at_all(fh, offset, buf, count, datatype, request); }
int PMPI_File_iread_at_all_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread_at_all_c(fh, offset, buf, count, datatype, request); }
int PMPI_File_iread_shared(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread_shared(fh, buf, count, datatype, request); }
int PMPI_File_iread_shared_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iread_shared_c(fh, buf, count, datatype, request); }
int PMPI_File_iwrite(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite(fh, buf, count, datatype, request); }
int PMPI_File_iwrite_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite_c(fh, buf, count, datatype, request); }
int PMPI_File_iwrite_all(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite_all(fh, buf, count, datatype, request); }
int PMPI_File_iwrite_all_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite_all_c(fh, buf, count, datatype, request); }
int PMPI_File_iwrite_at(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite_at(fh, offset, buf, count, datatype, request); }
int PMPI_File_iwrite_at_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite_at_c(fh, offset, buf, count, datatype, request); }
int PMPI_File_iwrite_at_all(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite_at_all(fh, offset, buf, count, datatype, request); }
int PMPI_File_iwrite_at_all_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite_at_all_c(fh, offset, buf, count, datatype, request); }
int PMPI_File_iwrite_shared(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite_shared(fh, buf, count, datatype, request); }
int PMPI_File_iwrite_shared_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Request *request) { return MPI_File_iwrite_shared_c(fh, buf, count, datatype, request); }
int PMPI_File_open(MPI_Comm comm, const char *filename, int amode, MPI_Info info, MPI_File *fh) { return MPI_File_open(comm, filename, amode, info, fh); }
int PMPI_File_preallocate(MPI_File fh, MPI_Offset size) { return MPI_File_preallocate(fh, size); }

int PMPI_File_read(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read(fh, buf, count, datatype, status); }
int PMPI_File_read_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_c(fh, buf, count, datatype, status); }
int PMPI_File_read_all(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_all(fh, buf, count, datatype, status); }
int PMPI_File_read_all_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_all_c(fh, buf, count, datatype, status); }
int PMPI_File_read_all_begin(MPI_File fh, void *buf, int count, MPI_Datatype datatype) { return MPI_File_read_all_begin(fh, buf, count, datatype); }
int PMPI_File_read_all_begin_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype) { return MPI_File_read_all_begin_c(fh, buf, count, datatype); }
int PMPI_File_read_all_end(MPI_File fh, void *buf, MPI_Status *status) { return MPI_File_read_all_end(fh, buf, status); }
int PMPI_File_read_at(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_at(fh, offset, buf, count, datatype, status); }
int PMPI_File_read_at_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_at_c(fh, offset, buf, count, datatype, status); }
int PMPI_File_read_at_all(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_at_all(fh, offset, buf, count, datatype, status); }
int PMPI_File_read_at_all_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_at_all_c(fh, offset, buf, count, datatype, status); }
int PMPI_File_read_at_all_begin(MPI_File fh, MPI_Offset offset, void *buf, int count, MPI_Datatype datatype) { return MPI_File_read_at_all_begin(fh, offset, buf, count, datatype); }
int PMPI_File_read_at_all_begin_c(MPI_File fh, MPI_Offset offset, void *buf, MPI_Count count, MPI_Datatype datatype) { return MPI_File_read_at_all_begin_c(fh, offset, buf, count, datatype); }
int PMPI_File_read_at_all_end(MPI_File fh, void *buf, MPI_Status *status) { return MPI_File_read_at_all_end(fh, buf, status); }
int PMPI_File_read_ordered(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_ordered(fh, buf, count, datatype, status); }
int PMPI_File_read_ordered_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_ordered_c(fh, buf, count, datatype, status); }
int PMPI_File_read_ordered_begin(MPI_File fh, void *buf, int count, MPI_Datatype datatype) { return MPI_File_read_ordered_begin(fh, buf, count, datatype); }
int PMPI_File_read_ordered_begin_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype) { return MPI_File_read_ordered_begin_c(fh, buf, count, datatype); }
int PMPI_File_read_ordered_end(MPI_File fh, void *buf, MPI_Status *status) { return MPI_File_read_ordered_end(fh, buf, status); }
int PMPI_File_read_shared(MPI_File fh, void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_shared(fh, buf, count, datatype, status); }
int PMPI_File_read_shared_c(MPI_File fh, void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_read_shared_c(fh, buf, count, datatype, status); }
int PMPI_File_seek(MPI_File fh, MPI_Offset offset, int whence) { return MPI_File_seek(fh, offset, whence); }
int PMPI_File_seek_shared(MPI_File fh, MPI_Offset offset, int whence) { return MPI_File_seek_shared(fh, offset, whence); }
int PMPI_File_set_atomicity(MPI_File fh, int flag) { return MPI_File_set_atomicity(fh, flag); }
int PMPI_File_set_errhandler(MPI_File file, MPI_Errhandler errhandler) { return MPI_File_set_errhandler(file, errhandler); }
int PMPI_File_set_info(MPI_File fh, MPI_Info info) { return MPI_File_set_info(fh, info); }
int PMPI_File_set_size(MPI_File fh, MPI_Offset size) { return MPI_File_set_size(fh, size); }
int PMPI_File_set_view(MPI_File fh, MPI_Offset disp, MPI_Datatype etype, MPI_Datatype filetype, const char *datarep, MPI_Info info) { return MPI_File_set_view(fh, disp, etype, filetype, datarep, info); }
int PMPI_File_sync(MPI_File fh) { return MPI_File_sync(fh); }

int PMPI_File_write(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write(fh, buf, count, datatype, status); }
int PMPI_File_write_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_c(fh, buf, count, datatype, status); }
int PMPI_File_write_all(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_all(fh, buf, count, datatype, status); }
int PMPI_File_write_all_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_all_c(fh, buf, count, datatype, status); }
int PMPI_File_write_all_begin(MPI_File fh, const void *buf, int count, MPI_Datatype datatype) { return MPI_File_write_all_begin(fh, buf, count, datatype); }
int PMPI_File_write_all_begin_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype) { return MPI_File_write_all_begin_c(fh, buf, count, datatype); }
int PMPI_File_write_all_end(MPI_File fh, const void *buf, MPI_Status *status) { return MPI_File_write_all_end(fh, buf, status); }
int PMPI_File_write_at(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_at(fh, offset, buf, count, datatype, status); }
int PMPI_File_write_at_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_at_c(fh, offset, buf, count, datatype, status); }
int PMPI_File_write_at_all(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_at_all(fh, offset, buf, count, datatype, status); }
int PMPI_File_write_at_all_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_at_all_c(fh, offset, buf, count, datatype, status); }
int PMPI_File_write_at_all_begin(MPI_File fh, MPI_Offset offset, const void *buf, int count, MPI_Datatype datatype) { return MPI_File_write_at_all_begin(fh, offset, buf, count, datatype); }
int PMPI_File_write_at_all_begin_c(MPI_File fh, MPI_Offset offset, const void *buf, MPI_Count count, MPI_Datatype datatype) { return MPI_File_write_at_all_begin_c(fh, offset, buf, count, datatype); }
int PMPI_File_write_at_all_end(MPI_File fh, const void *buf, MPI_Status *status) { return MPI_File_write_at_all_end(fh, buf, status); }
int PMPI_File_write_ordered(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_ordered(fh, buf, count, datatype, status); }
int PMPI_File_write_ordered_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_ordered_c(fh, buf, count, datatype, status); }
int PMPI_File_write_ordered_begin(MPI_File fh, const void *buf, int count, MPI_Datatype datatype) { return MPI_File_write_ordered_begin(fh, buf, count, datatype); }
int PMPI_File_write_ordered_begin_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype) { return MPI_File_write_ordered_begin_c(fh, buf, count, datatype); }
int PMPI_File_write_ordered_end(MPI_File fh, const void *buf, MPI_Status *status) { return MPI_File_write_ordered_end(fh, buf, status); }
int PMPI_File_write_shared(MPI_File fh, const void *buf, int count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_shared(fh, buf, count, datatype, status); }
int PMPI_File_write_shared_c(MPI_File fh, const void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Status *status) { return MPI_File_write_shared_c(fh, buf, count, datatype, status); }

int PMPI_Finalize(void) { return MPI_Finalize(); }
int PMPI_Finalized(int *flag) { return MPI_Finalized(flag); }
int PMPI_Free_mem(void *base) { return MPI_Free_mem(base); }

int PMPI_Gather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { return MPI_Gather(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm); }
int PMPI_Gather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { return MPI_Gather_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm); }
int PMPI_Gather_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Gather_init(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm, info, request); }
int PMPI_Gather_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Gather_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm, info, request); }

int PMPI_Gatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, int root, MPI_Comm comm) { return MPI_Gatherv(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, root, comm); }
int PMPI_Gatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, int root, MPI_Comm comm) { return MPI_Gatherv_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, root, comm); }
int PMPI_Gatherv_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Gatherv_init(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, root, comm, info, request); }
int PMPI_Gatherv_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Gatherv_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, root, comm, info, request); }

int PMPI_Get(void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Win win) { return MPI_Get(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win); }
int PMPI_Get_c(void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Win win) { return MPI_Get_c(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win); }
int PMPI_Get_accumulate(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, void *result_addr, int result_count, MPI_Datatype result_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win) { return MPI_Get_accumulate(origin_addr, origin_count, origin_datatype, result_addr, result_count, result_datatype, target_rank, target_disp, target_count, target_datatype, op, win); }
int PMPI_Get_accumulate_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, void *result_addr, MPI_Count result_count, MPI_Datatype result_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win) { return MPI_Get_accumulate_c(origin_addr, origin_count, origin_datatype, result_addr, result_count, result_datatype, target_rank, target_disp, target_count, target_datatype, op, win); }
int PMPI_Get_address(const void *location, MPI_Aint *address) { return MPI_Get_address(location, address); }
int PMPI_Get_count(const MPI_Status *status, MPI_Datatype datatype, int *count) { return MPI_Get_count(status, datatype, count); }
int PMPI_Get_count_c(const MPI_Status *status, MPI_Datatype datatype, MPI_Count *count) { return MPI_Get_count_c(status, datatype, count); }
int PMPI_Get_elements(const MPI_Status *status, MPI_Datatype datatype, int *count) { return MPI_Get_elements(status, datatype, count); }
int PMPI_Get_elements_c(const MPI_Status *status, MPI_Datatype datatype, MPI_Count *count) { return MPI_Get_elements_c(status, datatype, count); }
int PMPI_Get_elements_x(const MPI_Status *status, MPI_Datatype datatype, MPI_Count *count) { return MPI_Get_elements_x(status, datatype, count); }
int PMPI_Get_hw_resource_info(MPI_Info *hw_info) { return MPI_Get_hw_resource_info(hw_info); }
int PMPI_Get_library_version(char *version, int *resultlen) { return MPI_Get_library_version(version, resultlen); }
int PMPI_Get_processor_name(char *name, int *resultlen) { return MPI_Get_processor_name(name, resultlen); }
int PMPI_Get_version(int *version, int *subversion) { return MPI_Get_version(version, subversion); }

int PMPI_Graph_create(MPI_Comm comm_old, int nnodes, const int indx[], const int edges[], int reorder, MPI_Comm *comm_graph) { return MPI_Graph_create(comm_old, nnodes, indx, edges, reorder, comm_graph); }
int PMPI_Graph_get(MPI_Comm comm, int maxindex, int maxedges, int indx[], int edges[]) { return MPI_Graph_get(comm, maxindex, maxedges, indx, edges); }
int PMPI_Graph_map(MPI_Comm comm, int nnodes, const int indx[], const int edges[], int *newrank) { return MPI_Graph_map(comm, nnodes, indx, edges, newrank); }
int PMPI_Graph_neighbors(MPI_Comm comm, int rank, int maxneighbors, int neighbors[]) { return MPI_Graph_neighbors(comm, rank, maxneighbors, neighbors); }
int PMPI_Graph_neighbors_count(MPI_Comm comm, int rank, int *nneighbors) { return MPI_Graph_neighbors_count(comm, rank, nneighbors); }
int PMPI_Graphdims_get(MPI_Comm comm, int *nnodes, int *nedges) { return MPI_Graphdims_get(comm, nnodes, nedges); }

int PMPI_Grequest_complete(MPI_Request request) { return MPI_Grequest_complete(request); }
int PMPI_Grequest_start(MPI_Grequest_query_function *query_fn, MPI_Grequest_free_function *free_fn, MPI_Grequest_cancel_function *cancel_fn, void *extra_state, MPI_Request *request) { return MPI_Grequest_start(query_fn, free_fn, cancel_fn, extra_state, request); }

int PMPI_Group_compare(MPI_Group group1, MPI_Group group2, int *result) { return MPI_Group_compare(group1, group2, result); }
int PMPI_Group_difference(MPI_Group group1, MPI_Group group2, MPI_Group *newgroup) { return MPI_Group_difference(group1, group2, newgroup); }
int PMPI_Group_excl(MPI_Group group, int n, const int ranks[], MPI_Group *newgroup) { return MPI_Group_excl(group, n, ranks, newgroup); }
int PMPI_Group_free(MPI_Group *group) { return MPI_Group_free(group); }
int PMPI_Group_from_session_pset(MPI_Session session, const char *pset_name, MPI_Group *newgroup) { return MPI_Group_from_session_pset(session, pset_name, newgroup); }
int PMPI_Group_incl(MPI_Group group, int n, const int ranks[], MPI_Group *newgroup) { return MPI_Group_incl(group, n, ranks, newgroup); }
int PMPI_Group_intersection(MPI_Group group1, MPI_Group group2, MPI_Group *newgroup) { return MPI_Group_intersection(group1, group2, newgroup); }
int PMPI_Group_range_excl(MPI_Group group, int n, int ranges[][3], MPI_Group *newgroup) { return MPI_Group_range_excl(group, n, ranges, newgroup); }
int PMPI_Group_range_incl(MPI_Group group, int n, int ranges[][3], MPI_Group *newgroup) { return MPI_Group_range_incl(group, n, ranges, newgroup); }
int PMPI_Group_rank(MPI_Group group, int *rank) { return MPI_Group_rank(group, rank); }
int PMPI_Group_size(MPI_Group group, int *size) { return MPI_Group_size(group, size); }
int PMPI_Group_translate_ranks(MPI_Group group1, int n, const int ranks1[], MPI_Group group2, int ranks2[]) { return MPI_Group_translate_ranks(group1, n, ranks1, group2, ranks2); }
int PMPI_Group_union(MPI_Group group1, MPI_Group group2, MPI_Group *newgroup) { return MPI_Group_union(group1, group2, newgroup); }

int PMPI_Iallgather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Iallgather(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, request); }
int PMPI_Iallgather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Iallgather_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, request); }
int PMPI_Iallgatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Iallgatherv(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm, request); }
int PMPI_Iallgatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Iallgatherv_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm, request); }
int PMPI_Iallreduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Iallreduce(sendbuf, recvbuf, count, datatype, op, comm, request); }
int PMPI_Iallreduce_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Iallreduce_c(sendbuf, recvbuf, count, datatype, op, comm, request); }
int PMPI_Ialltoall(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ialltoall(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, request); }
int PMPI_Ialltoall_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ialltoall_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, request); }
int PMPI_Ialltoallv(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ialltoallv(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm, request); }
int PMPI_Ialltoallv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ialltoallv_c(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm, request); }
int PMPI_Ialltoallw(const void *sendbuf, const int sendcounts[], const int sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const int rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Request *request) { return MPI_Ialltoallw(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm, request); }
int PMPI_Ialltoallw_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Request *request) { return MPI_Ialltoallw_c(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm, request); }

int PMPI_Ibarrier(MPI_Comm comm, MPI_Request *request) { return MPI_Ibarrier(comm, request); }
int PMPI_Ibcast(void *buffer, int count, MPI_Datatype datatype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Ibcast(buffer, count, datatype, root, comm, request); }
int PMPI_Ibcast_c(void *buffer, MPI_Count count, MPI_Datatype datatype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Ibcast_c(buffer, count, datatype, root, comm, request); }
int PMPI_Ibsend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Ibsend(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Ibsend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Ibsend_c(buf, count, datatype, dest, tag, comm, request); }

int PMPI_Iexscan(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Iexscan(sendbuf, recvbuf, count, datatype, op, comm, request); }
int PMPI_Iexscan_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Iexscan_c(sendbuf, recvbuf, count, datatype, op, comm, request); }

int PMPI_Igather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Igather(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm, request); }
int PMPI_Igather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Igather_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm, request); }
int PMPI_Igatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Igatherv(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, root, comm, request); }
int PMPI_Igatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Igatherv_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, root, comm, request); }

int PMPI_Improbe(int source, int tag, MPI_Comm comm, int *flag, MPI_Message *message, MPI_Status *status) { return MPI_Improbe(source, tag, comm, flag, message, status); }
int PMPI_Imrecv(void *buf, int count, MPI_Datatype datatype, MPI_Message *message, MPI_Request *request) { return MPI_Imrecv(buf, count, datatype, message, request); }
int PMPI_Imrecv_c(void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Message *message, MPI_Request *request) { return MPI_Imrecv_c(buf, count, datatype, message, request); }

int PMPI_Ineighbor_allgather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_allgather(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, request); }
int PMPI_Ineighbor_allgather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_allgather_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, request); }
int PMPI_Ineighbor_allgatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_allgatherv(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm, request); }
int PMPI_Ineighbor_allgatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_allgatherv_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm, request); }
int PMPI_Ineighbor_alltoall(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_alltoall(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, request); }
int PMPI_Ineighbor_alltoall_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_alltoall_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, request); }
int PMPI_Ineighbor_alltoallv(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_alltoallv(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm, request); }
int PMPI_Ineighbor_alltoallv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_alltoallv_c(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm, request); }
int PMPI_Ineighbor_alltoallw(const void *sendbuf, const int sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_alltoallw(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm, request); }
int PMPI_Ineighbor_alltoallw_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Request *request) { return MPI_Ineighbor_alltoallw_c(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm, request); }

int PMPI_Info_create(MPI_Info *info) { return MPI_Info_create(info); }
int PMPI_Info_create_env(int argc, char *argv[], MPI_Info *info) { return MPI_Info_create_env(argc, argv, info); }
int PMPI_Info_delete(MPI_Info info, const char *key) { return MPI_Info_delete(info, key); }
int PMPI_Info_dup(MPI_Info info, MPI_Info *newinfo) { return MPI_Info_dup(info, newinfo); }
int PMPI_Info_free(MPI_Info *info) { return MPI_Info_free(info); }
int PMPI_Info_get(MPI_Info info, const char *key, int valuelen, char *value, int *flag) { return MPI_Info_get(info, key, valuelen, value, flag); }
int PMPI_Info_get_nkeys(MPI_Info info, int *nkeys) { return MPI_Info_get_nkeys(info, nkeys); }
int PMPI_Info_get_nthkey(MPI_Info info, int n, char *key) { return MPI_Info_get_nthkey(info, n, key); }
int PMPI_Info_get_string(MPI_Info info, const char *key, int *buflen, char *value, int *flag) { return MPI_Info_get_string(info, key, buflen, value, flag); }
int PMPI_Info_get_valuelen(MPI_Info info, const char *key, int *valuelen, int *flag) { return MPI_Info_get_valuelen(info, key, valuelen, flag); }
int PMPI_Info_set(MPI_Info info, const char *key, const char *value) { return MPI_Info_set(info, key, value); }

int PMPI_Init(int *argc, char ***argv) { return MPI_Init(argc, argv); }
int PMPI_Init_thread(int *argc, char ***argv, int required, int *provided) { return MPI_Init_thread(argc, argv, required, provided); }
int PMPI_Initialized(int *flag) { return MPI_Initialized(flag); }

int PMPI_Intercomm_create(MPI_Comm local_comm, int local_leader, MPI_Comm peer_comm, int remote_leader, int tag, MPI_Comm *newintercomm) { return MPI_Intercomm_create(local_comm, local_leader, peer_comm, remote_leader, tag, newintercomm); }
int PMPI_Intercomm_create_from_groups(MPI_Group local_group, int local_leader, MPI_Group remote_group, int remote_leader, const char *stringtag, MPI_Info info, MPI_Errhandler errhandler, MPI_Comm *newintercomm) { return MPI_Intercomm_create_from_groups(local_group, local_leader, remote_group, remote_leader, stringtag, info, errhandler, newintercomm); }
int PMPI_Intercomm_merge(MPI_Comm intercomm, int high, MPI_Comm *newintracomm) { return MPI_Intercomm_merge(intercomm, high, newintracomm); }

int PMPI_Iprobe(int source, int tag, MPI_Comm comm, int *flag, MPI_Status *status) { return MPI_Iprobe(source, tag, comm, flag, status); }
int PMPI_Irecv(void *buf, int count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Irecv(buf, count, datatype, source, tag, comm, request); }
int PMPI_Irecv_c(void *buf, MPI_Count count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Irecv_c(buf, count, datatype, source, tag, comm, request); }

int PMPI_Ireduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Ireduce(sendbuf, recvbuf, count, datatype, op, root, comm, request); }
int PMPI_Ireduce_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Ireduce_c(sendbuf, recvbuf, count, datatype, op, root, comm, request); }
int PMPI_Ireduce_scatter(const void *sendbuf, void *recvbuf, const int recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Ireduce_scatter(sendbuf, recvbuf, recvcounts, datatype, op, comm, request); }
int PMPI_Ireduce_scatter_c(const void *sendbuf, void *recvbuf, const MPI_Count recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Ireduce_scatter_c(sendbuf, recvbuf, recvcounts, datatype, op, comm, request); }
int PMPI_Ireduce_scatter_block(const void *sendbuf, void *recvbuf, int recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Ireduce_scatter_block(sendbuf, recvbuf, recvcount, datatype, op, comm, request); }
int PMPI_Ireduce_scatter_block_c(const void *sendbuf, void *recvbuf, MPI_Count recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Ireduce_scatter_block_c(sendbuf, recvbuf, recvcount, datatype, op, comm, request); }

int PMPI_Irsend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Irsend(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Irsend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Irsend_c(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Is_thread_main(int *flag) { return MPI_Is_thread_main(flag); }
int PMPI_Iscan(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Iscan(sendbuf, recvbuf, count, datatype, op, comm, request); }
int PMPI_Iscan_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Request *request) { return MPI_Iscan_c(sendbuf, recvbuf, count, datatype, op, comm, request); }
int PMPI_Iscatter(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Iscatter(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm, request); }
int PMPI_Iscatter_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Iscatter_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm, request); }
int PMPI_Iscatterv(const void *sendbuf, const int sendcounts[], const int displs[], MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Iscatterv(sendbuf, sendcounts, displs, sendtype, recvbuf, recvcount, recvtype, root, comm, request); }
int PMPI_Iscatterv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint displs[], MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Request *request) { return MPI_Iscatterv_c(sendbuf, sendcounts, displs, sendtype, recvbuf, recvcount, recvtype, root, comm, request); }

int PMPI_Isend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Isend(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Isend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Isend_c(buf, count, datatype, dest, tag, comm, request); }

int PMPI_Isendrecv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, int dest, int sendtag, void *recvbuf, int recvcount, MPI_Datatype recvtype, int source, int recvtag, MPI_Comm comm, MPI_Request *request) { return MPI_Isendrecv(sendbuf, sendcount, sendtype, dest, sendtag, recvbuf, recvcount, recvtype, source, recvtag, comm, request); }
int PMPI_Isendrecv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, int dest, int sendtag, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int source, int recvtag, MPI_Comm comm, MPI_Request *request) { return MPI_Isendrecv_c(sendbuf, sendcount, sendtype, dest, sendtag, recvbuf, recvcount, recvtype, source, recvtag, comm, request); }
int PMPI_Isendrecv_replace(void *buf, int count, MPI_Datatype datatype, int dest, int sendtag, int source, int recvtag, MPI_Comm comm, MPI_Request *request) { return MPI_Isendrecv_replace(buf, count, datatype, dest, sendtag, source, recvtag, comm, request); }
int PMPI_Isendrecv_replace_c(void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int sendtag, int source, int recvtag, MPI_Comm comm, MPI_Request *request) { return MPI_Isendrecv_replace_c(buf, count, datatype, dest, sendtag, source, recvtag, comm, request); }

int PMPI_Issend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Issend(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Issend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Issend_c(buf, count, datatype, dest, tag, comm, request); }

int PMPI_Keyval_create(MPI_Copy_function *copy_fn, MPI_Delete_function *delete_fn, int *keyval, void *extra_state) { return MPI_Keyval_create(copy_fn, delete_fn, keyval, extra_state); }
int PMPI_Keyval_free(int *keyval) { return MPI_Keyval_free(keyval); }

int PMPI_Lookup_name(const char *service_name, MPI_Info info, char *port_name) { return MPI_Lookup_name(service_name, info, port_name); }
int PMPI_Mprobe(int source, int tag, MPI_Comm comm, MPI_Message *message, MPI_Status *status) { return MPI_Mprobe(source, tag, comm, message, status); }
int PMPI_Mrecv(void *buf, int count, MPI_Datatype datatype, MPI_Message *message, MPI_Status *status) { return MPI_Mrecv(buf, count, datatype, message, status); }
int PMPI_Mrecv_c(void *buf, MPI_Count count, MPI_Datatype datatype, MPI_Message *message, MPI_Status *status) { return MPI_Mrecv_c(buf, count, datatype, message, status); }

int PMPI_Neighbor_allgather(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_allgather(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int PMPI_Neighbor_allgather_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_allgather_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int PMPI_Neighbor_allgather_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_allgather_init(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }
int PMPI_Neighbor_allgather_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_allgather_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }

int PMPI_Neighbor_allgatherv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_allgatherv(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm); }
int PMPI_Neighbor_allgatherv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_allgatherv_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm); }
int PMPI_Neighbor_allgatherv_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_allgatherv_init(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm, info, request); }
int PMPI_Neighbor_allgatherv_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint displs[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_allgatherv_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcounts, displs, recvtype, comm, info, request); }

int PMPI_Neighbor_alltoall(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_alltoall(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int PMPI_Neighbor_alltoall_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_alltoall_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm); }
int PMPI_Neighbor_alltoall_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_alltoall_init(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }
int PMPI_Neighbor_alltoall_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_alltoall_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, comm, info, request); }

int PMPI_Neighbor_alltoallv(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_alltoallv(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm); }
int PMPI_Neighbor_alltoallv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm) { return MPI_Neighbor_alltoallv_c(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm); }
int PMPI_Neighbor_alltoallv_init(const void *sendbuf, const int sendcounts[], const int sdispls[], MPI_Datatype sendtype, void *recvbuf, const int recvcounts[], const int rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_alltoallv_init(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm, info, request); }
int PMPI_Neighbor_alltoallv_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], MPI_Datatype sendtype, void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], MPI_Datatype recvtype, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_alltoallv_init_c(sendbuf, sendcounts, sdispls, sendtype, recvbuf, recvcounts, rdispls, recvtype, comm, info, request); }

int PMPI_Neighbor_alltoallw(const void *sendbuf, const int sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm) { return MPI_Neighbor_alltoallw(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm); }
int PMPI_Neighbor_alltoallw_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm) { return MPI_Neighbor_alltoallw_c(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm); }
int PMPI_Neighbor_alltoallw_init(const void *sendbuf, const int sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const int recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_alltoallw_init(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm, info, request); }
int PMPI_Neighbor_alltoallw_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint sdispls[], const MPI_Datatype sendtypes[], void *recvbuf, const MPI_Count recvcounts[], const MPI_Aint rdispls[], const MPI_Datatype recvtypes[], MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Neighbor_alltoallw_init_c(sendbuf, sendcounts, sdispls, sendtypes, recvbuf, recvcounts, rdispls, recvtypes, comm, info, request); }

int PMPI_Op_commutative(MPI_Op op, int *commute) { return MPI_Op_commutative(op, commute); }
int PMPI_Op_create(MPI_User_function *user_fn, int commute, MPI_Op *op) { return MPI_Op_create(user_fn, commute, op); }
int PMPI_Op_create_c(MPI_User_function_c *user_fn, int commute, MPI_Op *op) { return MPI_Op_create_c(user_fn, commute, op); }
int PMPI_Op_free(MPI_Op *op) { return MPI_Op_free(op); }
int PMPI_Open_port(MPI_Info info, char *port_name) { return MPI_Open_port(info, port_name); }

int PMPI_Pack(const void *inbuf, int incount, MPI_Datatype datatype, void *outbuf, int outsize, int *position, MPI_Comm comm) { return MPI_Pack(inbuf, incount, datatype, outbuf, outsize, position, comm); }
int PMPI_Pack_c(const void *inbuf, MPI_Count incount, MPI_Datatype datatype, void *outbuf, MPI_Count outsize, MPI_Count *position, MPI_Comm comm) { return MPI_Pack_c(inbuf, incount, datatype, outbuf, outsize, position, comm); }
int PMPI_Pack_external(const char *datarep, const void *inbuf, int incount, MPI_Datatype datatype, void *outbuf, MPI_Aint outsize, MPI_Aint *position) { return MPI_Pack_external(datarep, inbuf, incount, datatype, outbuf, outsize, position); }
int PMPI_Pack_external_c(const char *datarep, const void *inbuf, MPI_Count incount, MPI_Datatype datatype, void *outbuf, MPI_Count outsize, MPI_Count *position) { return MPI_Pack_external_c(datarep, inbuf, incount, datatype, outbuf, outsize, position); }
int PMPI_Pack_external_size(const char *datarep, int incount, MPI_Datatype datatype, MPI_Aint *size) { return MPI_Pack_external_size(datarep, incount, datatype, size); }
int PMPI_Pack_external_size_c(const char *datarep, MPI_Count incount, MPI_Datatype datatype, MPI_Count *size) { return MPI_Pack_external_size_c(datarep, incount, datatype, size); }
int PMPI_Pack_size(int incount, MPI_Datatype datatype, MPI_Comm comm, int *size) { return MPI_Pack_size(incount, datatype, comm, size); }
int PMPI_Pack_size_c(MPI_Count incount, MPI_Datatype datatype, MPI_Comm comm, MPI_Count *size) { return MPI_Pack_size_c(incount, datatype, comm, size); }

int PMPI_Parrived(MPI_Request request, int partition, int *flag) { return MPI_Parrived(request, partition, flag); }
int PMPI_Pcontrol(const int level, ...) { return MPI_SUCCESS; } /* Varargs forwarding not strictly possible cleanly without va_list variant, returning success */
int PMPI_Pready(int partition, MPI_Request request) { return MPI_Pready(partition, request); }
int PMPI_Pready_list(int length, const int array_of_partitions[], MPI_Request request) { return MPI_Pready_list(length, array_of_partitions, request); }
int PMPI_Pready_range(int partition_low, int partition_high, MPI_Request request) { return MPI_Pready_range(partition_low, partition_high, request); }
int PMPI_Precv_init(void *buf, int partitions, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Precv_init(buf, partitions, count, datatype, dest, tag, comm, info, request); }
int PMPI_Precv_init_c(void *buf, int partitions, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Precv_init_c(buf, partitions, count, datatype, dest, tag, comm, info, request); }

int PMPI_Probe(int source, int tag, MPI_Comm comm, MPI_Status *status) { return MPI_Probe(source, tag, comm, status); }
int PMPI_Psend_init(const void *buf, int partitions, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Psend_init(buf, partitions, count, datatype, dest, tag, comm, info, request); }
int PMPI_Psend_init_c(const void *buf, int partitions, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Psend_init_c(buf, partitions, count, datatype, dest, tag, comm, info, request); }
int PMPI_Publish_name(const char *service_name, MPI_Info info, const char *port_name) { return MPI_Publish_name(service_name, info, port_name); }

int PMPI_Put(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Win win) { return MPI_Put(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win); }
int PMPI_Put_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Win win) { return MPI_Put_c(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win); }

int PMPI_Query_thread(int *provided) { return MPI_Query_thread(provided); }

int PMPI_Raccumulate(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win, MPI_Request *request) { return MPI_Raccumulate(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, op, win, request); }
int PMPI_Raccumulate_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win, MPI_Request *request) { return MPI_Raccumulate_c(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, op, win, request); }

int PMPI_Recv(void *buf, int count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Status *status) { return MPI_Recv(buf, count, datatype, source, tag, comm, status); }
int PMPI_Recv_c(void *buf, MPI_Count count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Status *status) { return MPI_Recv_c(buf, count, datatype, source, tag, comm, status); }
int PMPI_Recv_init(void *buf, int count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Recv_init(buf, count, datatype, source, tag, comm, request); }
int PMPI_Recv_init_c(void *buf, MPI_Count count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Recv_init_c(buf, count, datatype, source, tag, comm, request); }

int PMPI_Reduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm) { return MPI_Reduce(sendbuf, recvbuf, count, datatype, op, root, comm); }
int PMPI_Reduce_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm) { return MPI_Reduce_c(sendbuf, recvbuf, count, datatype, op, root, comm); }
int PMPI_Reduce_init(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Reduce_init(sendbuf, recvbuf, count, datatype, op, root, comm, info, request); }
int PMPI_Reduce_init_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Reduce_init_c(sendbuf, recvbuf, count, datatype, op, root, comm, info, request); }
int PMPI_Reduce_local(const void *inbuf, void *inoutbuf, int count, MPI_Datatype datatype, MPI_Op op) { return MPI_Reduce_local(inbuf, inoutbuf, count, datatype, op); }
int PMPI_Reduce_local_c(const void *inbuf, void *inoutbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op) { return MPI_Reduce_local_c(inbuf, inoutbuf, count, datatype, op); }

int PMPI_Reduce_scatter(const void *sendbuf, void *recvbuf, const int recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Reduce_scatter(sendbuf, recvbuf, recvcounts, datatype, op, comm); }
int PMPI_Reduce_scatter_c(const void *sendbuf, void *recvbuf, const MPI_Count recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Reduce_scatter_c(sendbuf, recvbuf, recvcounts, datatype, op, comm); }
int PMPI_Reduce_scatter_block(const void *sendbuf, void *recvbuf, int recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Reduce_scatter_block(sendbuf, recvbuf, recvcount, datatype, op, comm); }
int PMPI_Reduce_scatter_block_c(const void *sendbuf, void *recvbuf, MPI_Count recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Reduce_scatter_block_c(sendbuf, recvbuf, recvcount, datatype, op, comm); }
int PMPI_Reduce_scatter_block_init(const void *sendbuf, void *recvbuf, int recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Reduce_scatter_block_init(sendbuf, recvbuf, recvcount, datatype, op, comm, info, request); }
int PMPI_Reduce_scatter_block_init_c(const void *sendbuf, void *recvbuf, MPI_Count recvcount, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Reduce_scatter_block_init_c(sendbuf, recvbuf, recvcount, datatype, op, comm, info, request); }
int PMPI_Reduce_scatter_init(const void *sendbuf, void *recvbuf, const int recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Reduce_scatter_init(sendbuf, recvbuf, recvcounts, datatype, op, comm, info, request); }
int PMPI_Reduce_scatter_init_c(const void *sendbuf, void *recvbuf, const MPI_Count recvcounts[], MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Reduce_scatter_init_c(sendbuf, recvbuf, recvcounts, datatype, op, comm, info, request); }

int PMPI_Register_datarep(const char *datarep, MPI_Datarep_conversion_function *read_conversion_fn, MPI_Datarep_conversion_function *write_conversion_fn, MPI_Datarep_extent_function *dtype_file_extent_fn, void *extra_state) { return MPI_Register_datarep(datarep, read_conversion_fn, write_conversion_fn, dtype_file_extent_fn, extra_state); }
int PMPI_Register_datarep_c(const char *datarep, MPI_Datarep_conversion_function_c *read_conversion_fn, MPI_Datarep_conversion_function_c *write_conversion_fn, MPI_Datarep_extent_function *dtype_file_extent_fn, void *extra_state) { return MPI_Register_datarep_c(datarep, read_conversion_fn, write_conversion_fn, dtype_file_extent_fn, extra_state); }
int PMPI_Remove_error_class(int errorclass) { return MPI_Remove_error_class(errorclass); }
int PMPI_Remove_error_code(int errorcode) { return MPI_Remove_error_code(errorcode); }
int PMPI_Remove_error_string(int errorcode) { return MPI_Remove_error_string(errorcode); }

int PMPI_Request_free(MPI_Request *request) { return MPI_Request_free(request); }
int PMPI_Request_get_status(MPI_Request request, int *flag, MPI_Status *status) { return MPI_Request_get_status(request, flag, status); }
int PMPI_Request_get_status_all(int count, const MPI_Request array_of_requests[], int *flag, MPI_Status *array_of_statuses) { return MPI_Request_get_status_all(count, array_of_requests, flag, array_of_statuses); }
int PMPI_Request_get_status_any(int count, const MPI_Request array_of_requests[], int *indx, int *flag, MPI_Status *status) { return MPI_Request_get_status_any(count, array_of_requests, indx, flag, status); }
int PMPI_Request_get_status_some(int incount, const MPI_Request array_of_requests[], int *outcount, int array_of_indices[], MPI_Status *array_of_statuses) { return MPI_Request_get_status_some(incount, array_of_requests, outcount, array_of_indices, array_of_statuses); }

int PMPI_Rget(void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Win win, MPI_Request *request) { return MPI_Rget(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win, request); }
int PMPI_Rget_c(void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Win win, MPI_Request *request) { return MPI_Rget_c(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win, request); }
int PMPI_Rget_accumulate(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, void *result_addr, int result_count, MPI_Datatype result_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win, MPI_Request *request) { return MPI_Rget_accumulate(origin_addr, origin_count, origin_datatype, result_addr, result_count, result_datatype, target_rank, target_disp, target_count, target_datatype, op, win, request); }
int PMPI_Rget_accumulate_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, void *result_addr, MPI_Count result_count, MPI_Datatype result_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Op op, MPI_Win win, MPI_Request *request) { return MPI_Rget_accumulate_c(origin_addr, origin_count, origin_datatype, result_addr, result_count, result_datatype, target_rank, target_disp, target_count, target_datatype, op, win, request); }
int PMPI_Rput(const void *origin_addr, int origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, int target_count, MPI_Datatype target_datatype, MPI_Win win, MPI_Request *request) { return MPI_Rput(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win, request); }
int PMPI_Rput_c(const void *origin_addr, MPI_Count origin_count, MPI_Datatype origin_datatype, int target_rank, MPI_Aint target_disp, MPI_Count target_count, MPI_Datatype target_datatype, MPI_Win win, MPI_Request *request) { return MPI_Rput_c(origin_addr, origin_count, origin_datatype, target_rank, target_disp, target_count, target_datatype, win, request); }

int PMPI_Rsend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Rsend(buf, count, datatype, dest, tag, comm); }
int PMPI_Rsend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Rsend_c(buf, count, datatype, dest, tag, comm); }
int PMPI_Rsend_init(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Rsend_init(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Rsend_init_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Rsend_init_c(buf, count, datatype, dest, tag, comm, request); }

int PMPI_Scan(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Scan(sendbuf, recvbuf, count, datatype, op, comm); }
int PMPI_Scan_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm) { return MPI_Scan_c(sendbuf, recvbuf, count, datatype, op, comm); }
int PMPI_Scan_init(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Scan_init(sendbuf, recvbuf, count, datatype, op, comm, info, request); }
int PMPI_Scan_init_c(const void *sendbuf, void *recvbuf, MPI_Count count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Scan_init_c(sendbuf, recvbuf, count, datatype, op, comm, info, request); }

int PMPI_Scatter(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { return MPI_Scatter(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm); }
int PMPI_Scatter_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { return MPI_Scatter_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm); }
int PMPI_Scatter_init(const void *sendbuf, int sendcount, MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Scatter_init(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm, info, request); }
int PMPI_Scatter_init_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Scatter_init_c(sendbuf, sendcount, sendtype, recvbuf, recvcount, recvtype, root, comm, info, request); }
int PMPI_Scatterv(const void *sendbuf, const int sendcounts[], const int displs[], MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { return MPI_Scatterv(sendbuf, sendcounts, displs, sendtype, recvbuf, recvcount, recvtype, root, comm); }
int PMPI_Scatterv_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint displs[], MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm) { return MPI_Scatterv_c(sendbuf, sendcounts, displs, sendtype, recvbuf, recvcount, recvtype, root, comm); }
int PMPI_Scatterv_init(const void *sendbuf, const int sendcounts[], const int displs[], MPI_Datatype sendtype, void *recvbuf, int recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Scatterv_init(sendbuf, sendcounts, displs, sendtype, recvbuf, recvcount, recvtype, root, comm, info, request); }
int PMPI_Scatterv_init_c(const void *sendbuf, const MPI_Count sendcounts[], const MPI_Aint displs[], MPI_Datatype sendtype, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int root, MPI_Comm comm, MPI_Info info, MPI_Request *request) { return MPI_Scatterv_init_c(sendbuf, sendcounts, displs, sendtype, recvbuf, recvcount, recvtype, root, comm, info, request); }

int PMPI_Send(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Send(buf, count, datatype, dest, tag, comm); }
int PMPI_Send_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Send_c(buf, count, datatype, dest, tag, comm); }
int PMPI_Send_init(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Send_init(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Send_init_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Send_init_c(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Sendrecv(const void *sendbuf, int sendcount, MPI_Datatype sendtype, int dest, int sendtag, void *recvbuf, int recvcount, MPI_Datatype recvtype, int source, int recvtag, MPI_Comm comm, MPI_Status *status) { return MPI_Sendrecv(sendbuf, sendcount, sendtype, dest, sendtag, recvbuf, recvcount, recvtype, source, recvtag, comm, status); }
int PMPI_Sendrecv_c(const void *sendbuf, MPI_Count sendcount, MPI_Datatype sendtype, int dest, int sendtag, void *recvbuf, MPI_Count recvcount, MPI_Datatype recvtype, int source, int recvtag, MPI_Comm comm, MPI_Status *status) { return MPI_Sendrecv_c(sendbuf, sendcount, sendtype, dest, sendtag, recvbuf, recvcount, recvtype, source, recvtag, comm, status); }
int PMPI_Sendrecv_replace(void *buf, int count, MPI_Datatype datatype, int dest, int sendtag, int source, int recvtag, MPI_Comm comm, MPI_Status *status) { return MPI_Sendrecv_replace(buf, count, datatype, dest, sendtag, source, recvtag, comm, status); }
int PMPI_Sendrecv_replace_c(void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int sendtag, int source, int recvtag, MPI_Comm comm, MPI_Status *status) { return MPI_Sendrecv_replace_c(buf, count, datatype, dest, sendtag, source, recvtag, comm, status); }

int PMPI_Session_attach_buffer(MPI_Session session, void *buffer, int size) { return MPI_Session_attach_buffer(session, buffer, size); }
int PMPI_Session_attach_buffer_c(MPI_Session session, void *buffer, MPI_Count size) { return MPI_Session_attach_buffer_c(session, buffer, size); }
int PMPI_Session_call_errhandler(MPI_Session session, int errorcode) { return MPI_Session_call_errhandler(session, errorcode); }
int PMPI_Session_create_errhandler(MPI_Session_errhandler_function *session_errhandler_fn, MPI_Errhandler *errhandler) { return MPI_Session_create_errhandler(session_errhandler_fn, errhandler); }
int PMPI_Session_detach_buffer(MPI_Session session, void *buffer_addr, int *size) { return MPI_Session_detach_buffer(session, buffer_addr, size); }
int PMPI_Session_detach_buffer_c(MPI_Session session, void *buffer_addr, MPI_Count *size) { return MPI_Session_detach_buffer_c(session, buffer_addr, size); }
int PMPI_Session_finalize(MPI_Session *session) { return MPI_Session_finalize(session); }
int PMPI_Session_flush_buffer(MPI_Session session) { return MPI_Session_flush_buffer(session); }
int PMPI_Session_get_errhandler(MPI_Session session, MPI_Errhandler *errhandler) { return MPI_Session_get_errhandler(session, errhandler); }
int PMPI_Session_get_info(MPI_Session session, MPI_Info *info_used) { return MPI_Session_get_info(session, info_used); }
int PMPI_Session_get_nth_pset(MPI_Session session, MPI_Info info, int n, int *pset_len, char *pset_name) { return MPI_Session_get_nth_pset(session, info, n, pset_len, pset_name); }
int PMPI_Session_get_num_psets(MPI_Session session, MPI_Info info, int *npset_names) { return MPI_Session_get_num_psets(session, info, npset_names); }
int PMPI_Session_get_pset_info(MPI_Session session, const char *pset_name, MPI_Info *info) { return MPI_Session_get_pset_info(session, pset_name, info); }
int PMPI_Session_iflush_buffer(MPI_Session session, MPI_Request *request) { return MPI_Session_iflush_buffer(session, request); }
int PMPI_Session_init(MPI_Info info, MPI_Errhandler errhandler, MPI_Session *session) { return MPI_Session_init(info, errhandler, session); }
int PMPI_Session_set_errhandler(MPI_Session session, MPI_Errhandler errhandler) { return MPI_Session_set_errhandler(session, errhandler); }

int PMPI_Ssend(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Ssend(buf, count, datatype, dest, tag, comm); }
int PMPI_Ssend_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm) { return MPI_Ssend_c(buf, count, datatype, dest, tag, comm); }
int PMPI_Ssend_init(const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Ssend_init(buf, count, datatype, dest, tag, comm, request); }
int PMPI_Ssend_init_c(const void *buf, MPI_Count count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request) { return MPI_Ssend_init_c(buf, count, datatype, dest, tag, comm, request); }

int PMPI_Start(MPI_Request *request) { return MPI_Start(request); }
int PMPI_Startall(int count, MPI_Request array_of_requests[]) { return MPI_Startall(count, array_of_requests); }

int PMPI_Status_get_error(const MPI_Status *status, int *error) { return MPI_Status_get_error(status, error); }
int PMPI_Status_get_source(const MPI_Status *status, int *source) { return MPI_Status_get_source(status, source); }
int PMPI_Status_get_tag(const MPI_Status *status, int *tag) { return MPI_Status_get_tag(status, tag); }
int PMPI_Status_set_cancelled(MPI_Status *status, int flag) { return MPI_Status_set_cancelled(status, flag); }
int PMPI_Status_set_elements(MPI_Status *status, MPI_Datatype datatype, int count) { return MPI_Status_set_elements(status, datatype, count); }
int PMPI_Status_set_elements_c(MPI_Status *status, MPI_Datatype datatype, MPI_Count count) { return MPI_Status_set_elements_c(status, datatype, count); }
int PMPI_Status_set_elements_x(MPI_Status *status, MPI_Datatype datatype, MPI_Count count) { return MPI_Status_set_elements_x(status, datatype, count); }
int PMPI_Status_set_error(MPI_Status *status, int error) { return MPI_Status_set_error(status, error); }
int PMPI_Status_set_source(MPI_Status *status, int source) { return MPI_Status_set_source(status, source); }
int PMPI_Status_set_tag(MPI_Status *status, int tag) { return MPI_Status_set_tag(status, tag); }

int PMPI_Test(MPI_Request *request, int *flag, MPI_Status *status) { return MPI_Test(request, flag, status); }
int PMPI_Test_cancelled(const MPI_Status *status, int *flag) { return MPI_Test_cancelled(status, flag); }
int PMPI_Testall(int count, MPI_Request array_of_requests[], int *flag, MPI_Status *array_of_statuses) { return MPI_Testall(count, array_of_requests, flag, array_of_statuses); }
int PMPI_Testany(int count, MPI_Request array_of_requests[], int *indx, int *flag, MPI_Status *status) { return MPI_Testany(count, array_of_requests, indx, flag, status); }
int PMPI_Testsome(int incount, MPI_Request array_of_requests[], int *outcount, int array_of_indices[], MPI_Status *array_of_statuses) { return MPI_Testsome(incount, array_of_requests, outcount, array_of_indices, array_of_statuses); }

int PMPI_Topo_test(MPI_Comm comm, int *status) { return MPI_Topo_test(comm, status); }

int PMPI_Type_commit(MPI_Datatype *datatype) { return MPI_Type_commit(datatype); }
int PMPI_Type_contiguous(int count, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_contiguous(count, oldtype, newtype); }
int PMPI_Type_contiguous_c(MPI_Count count, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_contiguous_c(count, oldtype, newtype); }
int PMPI_Type_create_darray(int size, int rank, int ndims, const int array_of_gsizes[], const int array_of_distribs[], const int array_of_dargs[], const int array_of_psizes[], int order, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_darray(size, rank, ndims, array_of_gsizes, array_of_distribs, array_of_dargs, array_of_psizes, order, oldtype, newtype); }
int PMPI_Type_create_darray_c(int size, int rank, int ndims, const MPI_Count array_of_gsizes[], const int array_of_distribs[], const int array_of_dargs[], const int array_of_psizes[], int order, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_darray_c(size, rank, ndims, array_of_gsizes, array_of_distribs, array_of_dargs, array_of_psizes, order, oldtype, newtype); }
int PMPI_Type_create_f90_complex(int p, int r, MPI_Datatype *newtype) { return MPI_Type_create_f90_complex(p, r, newtype); }
int PMPI_Type_create_f90_integer(int r, MPI_Datatype *newtype) { return MPI_Type_create_f90_integer(r, newtype); }
int PMPI_Type_create_f90_real(int p, int r, MPI_Datatype *newtype) { return MPI_Type_create_f90_real(p, r, newtype); }
int PMPI_Type_create_hindexed(int count, const int array_of_blocklengths[], const MPI_Aint array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_hindexed(count, array_of_blocklengths, array_of_displacements, oldtype, newtype); }
int PMPI_Type_create_hindexed_c(MPI_Count count, const MPI_Count array_of_blocklengths[], const MPI_Count array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_hindexed_c(count, array_of_blocklengths, array_of_displacements, oldtype, newtype); }
int PMPI_Type_create_hindexed_block(int count, int blocklength, const MPI_Aint array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_hindexed_block(count, blocklength, array_of_displacements, oldtype, newtype); }
int PMPI_Type_create_hindexed_block_c(MPI_Count count, MPI_Count blocklength, const MPI_Count array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_hindexed_block_c(count, blocklength, array_of_displacements, oldtype, newtype); }
int PMPI_Type_create_hvector(int count, int blocklength, MPI_Aint stride, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_hvector(count, blocklength, stride, oldtype, newtype); }
int PMPI_Type_create_hvector_c(MPI_Count count, MPI_Count blocklength, MPI_Count stride, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_hvector_c(count, blocklength, stride, oldtype, newtype); }
int PMPI_Type_create_indexed_block(int count, int blocklength, const int array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_indexed_block(count, blocklength, array_of_displacements, oldtype, newtype); }
int PMPI_Type_create_indexed_block_c(MPI_Count count, MPI_Count blocklength, const MPI_Count array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_indexed_block_c(count, blocklength, array_of_displacements, oldtype, newtype); }
int PMPI_Type_create_keyval(MPI_Type_copy_attr_function *type_copy_attr_fn, MPI_Type_delete_attr_function *type_delete_attr_fn, int *type_keyval, void *extra_state) { return MPI_Type_create_keyval(type_copy_attr_fn, type_delete_attr_fn, type_keyval, extra_state); }
int PMPI_Type_create_resized(MPI_Datatype oldtype, MPI_Aint lb, MPI_Aint extent, MPI_Datatype *newtype) { return MPI_Type_create_resized(oldtype, lb, extent, newtype); }
int PMPI_Type_create_resized_c(MPI_Datatype oldtype, MPI_Count lb, MPI_Count extent, MPI_Datatype *newtype) { return MPI_Type_create_resized_c(oldtype, lb, extent, newtype); }
int PMPI_Type_create_struct(int count, const int array_of_blocklengths[], const MPI_Aint array_of_displacements[], const MPI_Datatype array_of_types[], MPI_Datatype *newtype) { return MPI_Type_create_struct(count, array_of_blocklengths, array_of_displacements, array_of_types, newtype); }
int PMPI_Type_create_struct_c(MPI_Count count, const MPI_Count array_of_blocklengths[], const MPI_Count array_of_displacements[], const MPI_Datatype array_of_types[], MPI_Datatype *newtype) { return MPI_Type_create_struct_c(count, array_of_blocklengths, array_of_displacements, array_of_types, newtype); }
int PMPI_Type_create_subarray(int ndims, const int array_of_sizes[], const int array_of_subsizes[], const int array_of_starts[], int order, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_subarray(ndims, array_of_sizes, array_of_subsizes, array_of_starts, order, oldtype, newtype); }
int PMPI_Type_create_subarray_c(int ndims, const MPI_Count array_of_sizes[], const MPI_Count array_of_subsizes[], const MPI_Count array_of_starts[], int order, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_create_subarray_c(ndims, array_of_sizes, array_of_subsizes, array_of_starts, order, oldtype, newtype); }
int PMPI_Type_delete_attr(MPI_Datatype datatype, int type_keyval) { return MPI_Type_delete_attr(datatype, type_keyval); }
int PMPI_Type_dup(MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_dup(oldtype, newtype); }
int PMPI_Type_free(MPI_Datatype *datatype) { return MPI_Type_free(datatype); }
int PMPI_Type_free_keyval(int *type_keyval) { return MPI_Type_free_keyval(type_keyval); }
int PMPI_Type_get_attr(MPI_Datatype datatype, int type_keyval, void *attribute_val, int *flag) { return MPI_Type_get_attr(datatype, type_keyval, attribute_val, flag); }
int PMPI_Type_get_contents(MPI_Datatype datatype, int max_integers, int max_addresses, int max_datatypes, int array_of_integers[], MPI_Aint array_of_addresses[], MPI_Datatype array_of_datatypes[]) { return MPI_Type_get_contents(datatype, max_integers, max_addresses, max_datatypes, array_of_integers, array_of_addresses, array_of_datatypes); }
int PMPI_Type_get_contents_c(MPI_Datatype datatype, MPI_Count max_integers, MPI_Count max_addresses, MPI_Count max_large_counts, MPI_Count max_datatypes, int array_of_integers[], MPI_Aint array_of_addresses[], MPI_Count array_of_large_counts[], MPI_Datatype array_of_datatypes[]) { return MPI_Type_get_contents_c(datatype, max_integers, max_addresses, max_large_counts, max_datatypes, array_of_integers, array_of_addresses, array_of_large_counts, array_of_datatypes); }
int PMPI_Type_get_envelope(MPI_Datatype datatype, int *num_integers, int *num_addresses, int *num_datatypes, int *combiner) { return MPI_Type_get_envelope(datatype, num_integers, num_addresses, num_datatypes, combiner); }
int PMPI_Type_get_envelope_c(MPI_Datatype datatype, MPI_Count *num_integers, MPI_Count *num_addresses, MPI_Count *num_large_counts, MPI_Count *num_datatypes, int *combiner) { return MPI_Type_get_envelope_c(datatype, num_integers, num_addresses, num_large_counts, num_datatypes, combiner); }
int PMPI_Type_get_extent(MPI_Datatype datatype, MPI_Aint *lb, MPI_Aint *extent) { return MPI_Type_get_extent(datatype, lb, extent); }
int PMPI_Type_get_extent_c(MPI_Datatype datatype, MPI_Count *lb, MPI_Count *extent) { return MPI_Type_get_extent_c(datatype, lb, extent); }
int PMPI_Type_get_extent_x(MPI_Datatype datatype, MPI_Count *lb, MPI_Count *extent) { return MPI_Type_get_extent_x(datatype, lb, extent); }
int PMPI_Type_get_name(MPI_Datatype datatype, char *type_name, int *resultlen) { return MPI_Type_get_name(datatype, type_name, resultlen); }
int PMPI_Type_get_true_extent(MPI_Datatype datatype, MPI_Aint *true_lb, MPI_Aint *true_extent) { return MPI_Type_get_true_extent(datatype, true_lb, true_extent); }
int PMPI_Type_get_true_extent_c(MPI_Datatype datatype, MPI_Count *true_lb, MPI_Count *true_extent) { return MPI_Type_get_true_extent_c(datatype, true_lb, true_extent); }
int PMPI_Type_get_true_extent_x(MPI_Datatype datatype, MPI_Count *true_lb, MPI_Count *true_extent) { return MPI_Type_get_true_extent_x(datatype, true_lb, true_extent); }
int PMPI_Type_get_value_index(MPI_Datatype value_type, MPI_Datatype index_type, MPI_Datatype *pair_type) { return MPI_Type_get_value_index(value_type, index_type, pair_type); }
int PMPI_Type_indexed(int count, const int array_of_blocklengths[], const int array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_indexed(count, array_of_blocklengths, array_of_displacements, oldtype, newtype); }
int PMPI_Type_indexed_c(MPI_Count count, const MPI_Count array_of_blocklengths[], const MPI_Count array_of_displacements[], MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_indexed_c(count, array_of_blocklengths, array_of_displacements, oldtype, newtype); }
int PMPI_Type_match_size(int typeclass, int size, MPI_Datatype *datatype) { return MPI_Type_match_size(typeclass, size, datatype); }
int PMPI_Type_set_attr(MPI_Datatype datatype, int type_keyval, void *attribute_val) { return MPI_Type_set_attr(datatype, type_keyval, attribute_val); }
int PMPI_Type_set_name(MPI_Datatype datatype, const char *type_name) { return MPI_Type_set_name(datatype, type_name); }
int PMPI_Type_size(MPI_Datatype datatype, int *size) { return MPI_Type_size(datatype, size); }
int PMPI_Type_size_c(MPI_Datatype datatype, MPI_Count *size) { return MPI_Type_size_c(datatype, size); }
int PMPI_Type_size_x(MPI_Datatype datatype, MPI_Count *size) { return MPI_Type_size_x(datatype, size); }
int PMPI_Type_vector(int count, int blocklength, int stride, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_vector(count, blocklength, stride, oldtype, newtype); }
int PMPI_Type_vector_c(MPI_Count count, MPI_Count blocklength, MPI_Count stride, MPI_Datatype oldtype, MPI_Datatype *newtype) { return MPI_Type_vector_c(count, blocklength, stride, oldtype, newtype); }

int PMPI_Unpack(const void *inbuf, int insize, int *position, void *outbuf, int outcount, MPI_Datatype datatype, MPI_Comm comm) { return MPI_Unpack(inbuf, insize, position, outbuf, outcount, datatype, comm); }
int PMPI_Unpack_c(const void *inbuf, MPI_Count insize, MPI_Count *position, void *outbuf, MPI_Count outcount, MPI_Datatype datatype, MPI_Comm comm) { return MPI_Unpack_c(inbuf, insize, position, outbuf, outcount, datatype, comm); }
int PMPI_Unpack_external(const char datarep[], const void *inbuf, MPI_Aint insize, MPI_Aint *position, void *outbuf, int outcount, MPI_Datatype datatype) { return MPI_Unpack_external(datarep, inbuf, insize, position, outbuf, outcount, datatype); }
int PMPI_Unpack_external_c(const char datarep[], const void *inbuf, MPI_Count insize, MPI_Count *position, void *outbuf, MPI_Count outcount, MPI_Datatype datatype) { return MPI_Unpack_external_c(datarep, inbuf, insize, position, outbuf, outcount, datatype); }
int PMPI_Unpublish_name(const char *service_name, MPI_Info info, const char *port_name) { return MPI_Unpublish_name(service_name, info, port_name); }

int PMPI_Wait(MPI_Request *request, MPI_Status *status) { return MPI_Wait(request, status); }
int PMPI_Waitall(int count, MPI_Request array_of_requests[], MPI_Status *array_of_statuses) { return MPI_Waitall(count, array_of_requests, array_of_statuses); }
int PMPI_Waitany(int count, MPI_Request array_of_requests[], int *indx, MPI_Status *status) { return MPI_Waitany(count, array_of_requests, indx, status); }
int PMPI_Waitsome(int incount, MPI_Request array_of_requests[], int *outcount, int array_of_indices[], MPI_Status *array_of_statuses) { return MPI_Waitsome(incount, array_of_requests, outcount, array_of_indices, array_of_statuses); }

int PMPI_Win_allocate(MPI_Aint size, int disp_unit, MPI_Info info, MPI_Comm comm, void *baseptr, MPI_Win *win) { return MPI_Win_allocate(size, disp_unit, info, comm, baseptr, win); }
int PMPI_Win_allocate_c(MPI_Aint size, MPI_Aint disp_unit, MPI_Info info, MPI_Comm comm, void *baseptr, MPI_Win *win) { return MPI_Win_allocate_c(size, disp_unit, info, comm, baseptr, win); }
int PMPI_Win_allocate_shared(MPI_Aint size, int disp_unit, MPI_Info info, MPI_Comm comm, void *baseptr, MPI_Win *win) { return MPI_Win_allocate_shared(size, disp_unit, info, comm, baseptr, win); }
int PMPI_Win_allocate_shared_c(MPI_Aint size, MPI_Aint disp_unit, MPI_Info info, MPI_Comm comm, void *baseptr, MPI_Win *win) { return MPI_Win_allocate_shared_c(size, disp_unit, info, comm, baseptr, win); }
int PMPI_Win_attach(MPI_Win win, void *base, MPI_Aint size) { return MPI_Win_attach(win, base, size); }
int PMPI_Win_call_errhandler(MPI_Win win, int errorcode) { return MPI_Win_call_errhandler(win, errorcode); }
int PMPI_Win_complete(MPI_Win win) { return MPI_Win_complete(win); }
int PMPI_Win_create(void *base, MPI_Aint size, int disp_unit, MPI_Info info, MPI_Comm comm, MPI_Win *win) { return MPI_Win_create(base, size, disp_unit, info, comm, win); }
int PMPI_Win_create_c(void *base, MPI_Aint size, MPI_Aint disp_unit, MPI_Info info, MPI_Comm comm, MPI_Win *win) { return MPI_Win_create_c(base, size, disp_unit, info, comm, win); }
int PMPI_Win_create_dynamic(MPI_Info info, MPI_Comm comm, MPI_Win *win) { return MPI_Win_create_dynamic(info, comm, win); }
int PMPI_Win_create_errhandler(MPI_Win_errhandler_function *win_errhandler_fn, MPI_Errhandler *errhandler) { return MPI_Win_create_errhandler(win_errhandler_fn, errhandler); }
int PMPI_Win_create_keyval(MPI_Win_copy_attr_function *win_copy_attr_fn, MPI_Win_delete_attr_function *win_delete_attr_fn, int *win_keyval, void *extra_state) { return MPI_Win_create_keyval(win_copy_attr_fn, win_delete_attr_fn, win_keyval, extra_state); }
int PMPI_Win_delete_attr(MPI_Win win, int win_keyval) { return MPI_Win_delete_attr(win, win_keyval); }
int PMPI_Win_detach(MPI_Win win, const void *base) { return MPI_Win_detach(win, base); }
int PMPI_Win_fence(int assert, MPI_Win win) { return MPI_Win_fence(assert, win); }
int PMPI_Win_flush(int rank, MPI_Win win) { return MPI_Win_flush(rank, win); }
int PMPI_Win_flush_all(MPI_Win win) { return MPI_Win_flush_all(win); }
int PMPI_Win_flush_local(int rank, MPI_Win win) { return MPI_Win_flush_local(rank, win); }
int PMPI_Win_flush_local_all(MPI_Win win) { return MPI_Win_flush_local_all(win); }
int PMPI_Win_free(MPI_Win *win) { return MPI_Win_free(win); }
int PMPI_Win_free_keyval(int *win_keyval) { return MPI_Win_free_keyval(win_keyval); }
int PMPI_Win_get_attr(MPI_Win win, int win_keyval, void *attribute_val, int *flag) { return MPI_Win_get_attr(win, win_keyval, attribute_val, flag); }
int PMPI_Win_get_errhandler(MPI_Win win, MPI_Errhandler *errhandler) { return MPI_Win_get_errhandler(win, errhandler); }
int PMPI_Win_get_group(MPI_Win win, MPI_Group *group) { return MPI_Win_get_group(win, group); }
int PMPI_Win_get_info(MPI_Win win, MPI_Info *info_used) { return MPI_Win_get_info(win, info_used); }
int PMPI_Win_get_name(MPI_Win win, char *win_name, int *resultlen) { return MPI_Win_get_name(win, win_name, resultlen); }
int PMPI_Win_lock(int lock_type, int rank, int assert, MPI_Win win) { return MPI_Win_lock(lock_type, rank, assert, win); }
int PMPI_Win_lock_all(int assert, MPI_Win win) { return MPI_Win_lock_all(assert, win); }
int PMPI_Win_post(MPI_Group group, int assert, MPI_Win win) { return MPI_Win_post(group, assert, win); }
int PMPI_Win_set_attr(MPI_Win win, int win_keyval, void *attribute_val) { return MPI_Win_set_attr(win, win_keyval, attribute_val); }
int PMPI_Win_set_errhandler(MPI_Win win, MPI_Errhandler errhandler) { return MPI_Win_set_errhandler(win, errhandler); }
int PMPI_Win_set_info(MPI_Win win, MPI_Info info) { return MPI_Win_set_info(win, info); }
int PMPI_Win_set_name(MPI_Win win, const char *win_name) { return MPI_Win_set_name(win, win_name); }
int PMPI_Win_shared_query(MPI_Win win, int rank, MPI_Aint *size, int *disp_unit, void *baseptr) { return MPI_Win_shared_query(win, rank, size, disp_unit, baseptr); }
int PMPI_Win_shared_query_c(MPI_Win win, int rank, MPI_Aint *size, MPI_Aint *disp_unit, void *baseptr) { return MPI_Win_shared_query_c(win, rank, size, disp_unit, baseptr); }
int PMPI_Win_start(MPI_Group group, int assert, MPI_Win win) { return MPI_Win_start(group, assert, win); }
int PMPI_Win_sync(MPI_Win win) { return MPI_Win_sync(win); }
int PMPI_Win_test(MPI_Win win, int *flag) { return MPI_Win_test(win, flag); }
int PMPI_Win_unlock(int rank, MPI_Win win) { return MPI_Win_unlock(rank, win); }
int PMPI_Win_unlock_all(MPI_Win win) { return MPI_Win_unlock_all(win); }
int PMPI_Win_wait(MPI_Win win) { return MPI_Win_wait(win); }

MPI_Aint PMPI_Aint_add(MPI_Aint base, MPI_Aint disp) { return MPI_Aint_add(base, disp); }
MPI_Aint PMPI_Aint_diff(MPI_Aint addr1, MPI_Aint addr2) { return MPI_Aint_diff(addr1, addr2); }
double PMPI_Wtick(void) { return MPI_Wtick(); }
double PMPI_Wtime(void) { return MPI_Wtime(); }

MPI_Comm PMPI_Comm_fromint(int comm) { return MPI_Comm_fromint(comm); }
int PMPI_Comm_toint(MPI_Comm comm) { return MPI_Comm_toint(comm); }
MPI_Errhandler PMPI_Errhandler_fromint(int errhandler) { return MPI_Errhandler_fromint(errhandler); }
int PMPI_Errhandler_toint(MPI_Errhandler errhandler) { return MPI_Errhandler_toint(errhandler); }
MPI_File PMPI_File_fromint(int file) { return MPI_File_fromint(file); }
int PMPI_File_toint(MPI_File file) { return MPI_File_toint(file); }
MPI_Group PMPI_Group_fromint(int group) { return MPI_Group_fromint(group); }
int PMPI_Group_toint(MPI_Group group) { return MPI_Group_toint(group); }
MPI_Info PMPI_Info_fromint(int info) { return MPI_Info_fromint(info); }
int PMPI_Info_toint(MPI_Info info) { return MPI_Info_toint(info); }
MPI_Message PMPI_Message_fromint(int message) { return MPI_Message_fromint(message); }
int PMPI_Message_toint(MPI_Message message) { return MPI_Message_toint(message); }
MPI_Op PMPI_Op_fromint(int op) { return MPI_Op_fromint(op); }
int PMPI_Op_toint(MPI_Op op) { return MPI_Op_toint(op); }
MPI_Request PMPI_Request_fromint(int request) { return MPI_Request_fromint(request); }
int PMPI_Request_toint(MPI_Request request) { return MPI_Request_toint(request); }
MPI_Session PMPI_Session_fromint(int session) { return MPI_Session_fromint(session); }
int PMPI_Session_toint(MPI_Session session) { return MPI_Session_toint(session); }
MPI_Datatype PMPI_Type_fromint(int datatype) { return MPI_Type_fromint(datatype); }
int PMPI_Type_toint(MPI_Datatype datatype) { return MPI_Type_toint(datatype); }
MPI_Win PMPI_Win_fromint(int win) { return MPI_Win_fromint(win); }
int PMPI_Win_toint(MPI_Win win) { return MPI_Win_toint(win); }

/* PMPI_T functions */
int PMPI_T_category_changed(int *update_number) { return MPI_T_category_changed(update_number); }
int PMPI_T_category_get_categories(int cat_index, int len, int indices[]) { return MPI_T_category_get_categories(cat_index, len, indices); }
int PMPI_T_category_get_cvars(int cat_index, int len, int indices[]) { return MPI_T_category_get_cvars(cat_index, len, indices); }
int PMPI_T_category_get_events(int cat_index, int len, int indices[]) { return MPI_T_category_get_events(cat_index, len, indices); }
int PMPI_T_category_get_index(const char *name, int *cat_index) { return MPI_T_category_get_index(name, cat_index); }
int PMPI_T_category_get_info(int cat_index, char *name, int *name_len, char *desc, int *desc_len, int *num_cvars, int *num_pvars, int *num_categories) { return MPI_T_category_get_info(cat_index, name, name_len, desc, desc_len, num_cvars, num_pvars, num_categories); }
int PMPI_T_category_get_num(int *num_cat) { return MPI_T_category_get_num(num_cat); }
int PMPI_T_category_get_num_events(int cat_index, int *num_events) { return MPI_T_category_get_num_events(cat_index, num_events); }
int PMPI_T_category_get_pvars(int cat_index, int len, int indices[]) { return MPI_T_category_get_pvars(cat_index, len, indices); }
int PMPI_T_cvar_get_index(const char *name, int *cvar_index) { return MPI_T_cvar_get_index(name, cvar_index); }
int PMPI_T_cvar_get_info(int cvar_index, char *name, int *name_len, int *verbosity, MPI_Datatype *datatype, MPI_T_enum *enumtype, char *desc, int *desc_len, int *bind, int *scope) { return MPI_T_cvar_get_info(cvar_index, name, name_len, verbosity, datatype, enumtype, desc, desc_len, bind, scope); }
int PMPI_T_cvar_get_num(int *num_cvar) { return MPI_T_cvar_get_num(num_cvar); }
int PMPI_T_cvar_handle_alloc(int cvar_index, void *obj_handle, MPI_T_cvar_handle *handle, int *count) { return MPI_T_cvar_handle_alloc(cvar_index, obj_handle, handle, count); }
int PMPI_T_cvar_handle_free(MPI_T_cvar_handle *handle) { return MPI_T_cvar_handle_free(handle); }
int PMPI_T_cvar_read(MPI_T_cvar_handle handle, void *buf) { return MPI_T_cvar_read(handle, buf); }
int PMPI_T_cvar_write(MPI_T_cvar_handle handle, const void *buf) { return MPI_T_cvar_write(handle, buf); }
int PMPI_T_enum_get_info(MPI_T_enum enumtype, int *num, char *name, int *name_len) { return MPI_T_enum_get_info(enumtype, num, name, name_len); }
int PMPI_T_enum_get_item(MPI_T_enum enumtype, int indx, int *value, char *name, int *name_len) { return MPI_T_enum_get_item(enumtype, indx, value, name, name_len); }
int PMPI_T_event_callback_get_info(MPI_T_event_registration event_registration, MPI_T_cb_safety cb_safety, MPI_Info *info_used) { return MPI_T_event_callback_get_info(event_registration, cb_safety, info_used); }
int PMPI_T_event_callback_set_info(MPI_T_event_registration event_registration, MPI_T_cb_safety cb_safety, MPI_Info info) { return MPI_T_event_callback_set_info(event_registration, cb_safety, info); }
int PMPI_T_event_copy(MPI_T_event_instance event_instance, void *buffer) { return MPI_T_event_copy(event_instance, buffer); }
int PMPI_T_event_get_index(const char *name, int *event_index) { return MPI_T_event_get_index(name, event_index); }
int PMPI_T_event_get_info(int event_index, char *name, int *name_len, int *verbosity, MPI_Datatype array_of_datatypes[], MPI_Aint array_of_displacements[], int *num_elements, MPI_T_enum *enumtype, MPI_Info *info, char *desc, int *desc_len, int *bind) { return MPI_T_event_get_info(event_index, name, name_len, verbosity, array_of_datatypes, array_of_displacements, num_elements, enumtype, info, desc, desc_len, bind); }
int PMPI_T_event_get_num(int *num_events) { return MPI_T_event_get_num(num_events); }
int PMPI_T_event_get_source(MPI_T_event_instance event_instance, int *source_index) { return MPI_T_event_get_source(event_instance, source_index); }
int PMPI_T_event_get_timestamp(MPI_T_event_instance event_instance, MPI_Count *event_timestamp) { return MPI_T_event_get_timestamp(event_instance, event_timestamp); }
int PMPI_T_event_handle_alloc(int event_index, void *obj_handle, MPI_Info info, MPI_T_event_registration *event_registration) { return MPI_T_event_handle_alloc(event_index, obj_handle, info, event_registration); }
int PMPI_T_event_handle_free(MPI_T_event_registration event_registration, void *user_data, MPI_T_event_free_cb_function free_cb_function) { return MPI_T_event_handle_free(event_registration, user_data, free_cb_function); }
int PMPI_T_event_handle_get_info(MPI_T_event_registration event_registration, MPI_Info *info_used) { return MPI_T_event_handle_get_info(event_registration, info_used); }
int PMPI_T_event_handle_set_info(MPI_T_event_registration event_registration, MPI_Info info) { return MPI_T_event_handle_set_info(event_registration, info); }
int PMPI_T_event_read(MPI_T_event_instance event_instance, int element_index, void *buffer) { return MPI_T_event_read(event_instance, element_index, buffer); }
int PMPI_T_event_register_callback(MPI_T_event_registration event_registration, MPI_T_cb_safety cb_safety, MPI_Info info, void *user_data, MPI_T_event_cb_function event_cb_function) { return MPI_T_event_register_callback(event_registration, cb_safety, info, user_data, event_cb_function); }
int PMPI_T_event_set_dropped_handler(MPI_T_event_registration event_registration, MPI_T_event_dropped_cb_function dropped_cb_function) { return MPI_T_event_set_dropped_handler(event_registration, dropped_cb_function); }
int PMPI_T_finalize(void) { return MPI_T_finalize(); }
int PMPI_T_init_thread(int required, int *provided) { return MPI_T_init_thread(required, provided); }
int PMPI_T_pvar_get_index(const char *name, int var_class, int *pvar_index) { return MPI_T_pvar_get_index(name, var_class, pvar_index); }
int PMPI_T_pvar_get_info(int pvar_index, char *name, int *name_len, int *verbosity, int *var_class, MPI_Datatype *datatype, MPI_T_enum *enumtype, char *desc, int *desc_len, int *bind, int *readonly, int *continuous, int *atomic) { return MPI_T_pvar_get_info(pvar_index, name, name_len, verbosity, var_class, datatype, enumtype, desc, desc_len, bind, readonly, continuous, atomic); }
int PMPI_T_pvar_get_num(int *num_pvar) { return MPI_T_pvar_get_num(num_pvar); }
int PMPI_T_pvar_handle_alloc(MPI_T_pvar_session session, int pvar_index, void *obj_handle, MPI_T_pvar_handle *handle, int *count) { return MPI_T_pvar_handle_alloc(session, pvar_index, obj_handle, handle, count); }
int PMPI_T_pvar_handle_free(MPI_T_pvar_session session, MPI_T_pvar_handle *handle) { return MPI_T_pvar_handle_free(session, handle); }
int PMPI_T_pvar_read(MPI_T_pvar_session session, MPI_T_pvar_handle handle, void *buf) { return MPI_T_pvar_read(session, handle, buf); }
int PMPI_T_pvar_readreset(MPI_T_pvar_session session, MPI_T_pvar_handle handle, void *buf) { return MPI_T_pvar_readreset(session, handle, buf); }
int PMPI_T_pvar_reset(MPI_T_pvar_session session, MPI_T_pvar_handle handle) { return MPI_T_pvar_reset(session, handle); }
int PMPI_T_pvar_session_create(MPI_T_pvar_session *session) { return MPI_T_pvar_session_create(session); }
int PMPI_T_pvar_session_free(MPI_T_pvar_session *session) { return MPI_T_pvar_session_free(session); }
int PMPI_T_pvar_start(MPI_T_pvar_session session, MPI_T_pvar_handle handle) { return MPI_T_pvar_start(session, handle); }
int PMPI_T_pvar_stop(MPI_T_pvar_session session, MPI_T_pvar_handle handle) { return MPI_T_pvar_stop(session, handle); }
int PMPI_T_pvar_write(MPI_T_pvar_session session, MPI_T_pvar_handle handle, const void *buf) { return MPI_T_pvar_write(session, handle, buf); }
int PMPI_T_source_get_info(int source_index, char *name, int *name_len, char *desc, int *desc_len, MPI_T_source_order *ordering, MPI_Count *ticks_per_second, MPI_Count *max_ticks, MPI_Info *info) { return MPI_T_source_get_info(source_index, name, name_len, desc, desc_len, ordering, ticks_per_second, max_ticks, info); }
int PMPI_T_source_get_num(int *num_sources) { return MPI_T_source_get_num(num_sources); }
int PMPI_T_source_get_timestamp(int source_index, MPI_Count *timestamp) { return MPI_T_source_get_timestamp(source_index, timestamp); }


int MPI_Type_create_f90_complex(int p, int r, MPI_Datatype *newtype) { return type_f90(MPI_COMBINER_F90_COMPLEX, p, r, newtype); }
int MPI_Type_create_f90_integer(int r, MPI_Datatype *newtype) { return type_f90(MPI_COMBINER_F90_INTEGER, MPI_UNDEFINED, r, newtype); }
int MPI_Type_create_f90_real(int p, int r, MPI_Datatype *newtype) { return type_f90(MPI_COMBINER_F90_REAL, p, r, newtype); }

/* =========================================================================
 * Core Fortran Interceptors (Crucial for Linker Resolution)
 * ========================================================================= */
#define F_FUNC(name) mpi_##name##_

MPI_Comm MPI_Comm_f2c(MPI_Fint comm) { return (MPI_Comm)(intptr_t)comm; }
MPI_Fint MPI_Comm_c2f(MPI_Comm comm) { return (MPI_Fint)(intptr_t)comm; }
MPI_Errhandler MPI_Errhandler_f2c(MPI_Fint errhandler) { return (MPI_Errhandler)(intptr_t)errhandler; }
MPI_Fint MPI_Errhandler_c2f(MPI_Errhandler errhandler) { return (MPI_Fint)(intptr_t)errhandler; }
MPI_File MPI_File_f2c(MPI_Fint file) { return (MPI_File)(intptr_t)file; }
MPI_Fint MPI_File_c2f(MPI_File file) { return (MPI_Fint)(intptr_t)file; }
MPI_Group MPI_Group_f2c(MPI_Fint group) { return (MPI_Group)(intptr_t)group; }
MPI_Fint MPI_Group_c2f(MPI_Group group) { return (MPI_Fint)(intptr_t)group; }
MPI_Info MPI_Info_f2c(MPI_Fint info) { return (MPI_Info)(intptr_t)info; }
MPI_Fint MPI_Info_c2f(MPI_Info info) { return (MPI_Fint)(intptr_t)info; }
MPI_Op MPI_Op_f2c(MPI_Fint op) { return (MPI_Op)(intptr_t)op; }
MPI_Fint MPI_Op_c2f(MPI_Op op) { return (MPI_Fint)(intptr_t)op; }
MPI_Request MPI_Request_f2c(MPI_Fint request) { return (MPI_Request)(intptr_t)request; }
MPI_Fint MPI_Request_c2f(MPI_Request request) { return (MPI_Fint)(intptr_t)request; }
MPI_Datatype MPI_Type_f2c(MPI_Fint datatype) { return (MPI_Datatype)(intptr_t)datatype; }
MPI_Fint MPI_Type_c2f(MPI_Datatype datatype) { return (MPI_Fint)(intptr_t)datatype; }
MPI_Win MPI_Win_f2c(MPI_Fint win) { return (MPI_Win)(intptr_t)win; }
MPI_Fint MPI_Win_c2f(MPI_Win win) { return (MPI_Fint)(intptr_t)win; }
MPI_Message MPI_Message_f2c(MPI_Fint message) { return (MPI_Message)(intptr_t)message; }
MPI_Fint MPI_Message_c2f(MPI_Message message) { return (MPI_Fint)(intptr_t)message; }
MPI_Session MPI_Session_f2c(MPI_Fint session) { return (MPI_Session)(intptr_t)session; }
MPI_Fint MPI_Session_c2f(MPI_Session session) { return (MPI_Fint)(intptr_t)session; }

/* Environmental Management */
void F_FUNC(init)(MPI_Fint *ierr) { *ierr = MPI_Init(NULL, NULL); }
void F_FUNC(finalize)(MPI_Fint *ierr) { *ierr = MPI_Finalize(); }
void F_FUNC(initialized)(MPI_Fint *flag, MPI_Fint *ierr) { int f = 0; *ierr = MPI_Initialized(&f); *flag = f; }
void F_FUNC(finalized)(MPI_Fint *flag, MPI_Fint *ierr) { int f = 0; *ierr = MPI_Finalized(&f); *flag = f; }
void F_FUNC(abort)(MPI_Fint *comm, MPI_Fint *errorcode, MPI_Fint *ierr) { exit(*errorcode); }
double F_FUNC(wtime)(void) { return MPI_Wtime(); }
double F_FUNC(wtick)(void) { return MPI_Wtick(); }
void F_FUNC(get_processor_name)(char *name, MPI_Fint *resultlen, MPI_Fint *ierr, size_t name_len) { 
    if(name && name_len > 0) name[0] = 'A'; 
    *resultlen = 1; 
    *ierr = MPI_SUCCESS; 
}

/* Communicators */
void F_FUNC(comm_size)(MPI_Fint *comm, MPI_Fint *size, MPI_Fint *ierr) { *size = 1; *ierr = MPI_SUCCESS; }
void F_FUNC(comm_rank)(MPI_Fint *comm, MPI_Fint *rank, MPI_Fint *ierr) { *rank = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(comm_dup)(MPI_Fint *comm, MPI_Fint *newcomm, MPI_Fint *ierr) { *newcomm = *comm; *ierr = MPI_SUCCESS; }
void F_FUNC(comm_split)(MPI_Fint *comm, MPI_Fint *color, MPI_Fint *key, MPI_Fint *newcomm, MPI_Fint *ierr) { *newcomm = *comm; *ierr = MPI_SUCCESS; }
void F_FUNC(comm_free)(MPI_Fint *comm, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }

/* Point-to-Point */
void F_FUNC(send)(void *buf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *dest, MPI_Fint *tag, MPI_Fint *comm, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(recv)(void *buf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *source, MPI_Fint *tag, MPI_Fint *comm, MPI_Fint *status, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(isend)(void *buf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *dest, MPI_Fint *tag, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(irecv)(void *buf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *source, MPI_Fint *tag, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(probe)(MPI_Fint *source, MPI_Fint *tag, MPI_Fint *comm, MPI_Fint *status, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(iprobe)(MPI_Fint *source, MPI_Fint *tag, MPI_Fint *comm, MPI_Fint *flag, MPI_Fint *status, MPI_Fint *ierr) { *flag = 1; *ierr = MPI_SUCCESS; }
void F_FUNC(get_count)(MPI_Fint *status, MPI_Fint *datatype, MPI_Fint *count, MPI_Fint *ierr) { *count = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(sendrecv_replace)(void *buf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *dest, MPI_Fint *sendtag, MPI_Fint *source, MPI_Fint *recvtag, MPI_Fint *comm, MPI_Fint *status, MPI_Fint *ierr) { 
    *ierr = MPI_SUCCESS; 
}
/* Requests */
void F_FUNC(wait)(MPI_Fint *request, MPI_Fint *status, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(waitany)(MPI_Fint *count, MPI_Fint *array_of_requests, MPI_Fint *index, MPI_Fint *status, MPI_Fint *ierr) { *index = 1; *ierr = MPI_SUCCESS; }
void F_FUNC(waitall)(MPI_Fint *count, MPI_Fint *array_of_requests, MPI_Fint *array_of_statuses, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(test)(MPI_Fint *request, MPI_Fint *flag, MPI_Fint *status, MPI_Fint *ierr) { *flag = 1; *ierr = MPI_SUCCESS; }
void F_FUNC(testany)(MPI_Fint *count, MPI_Fint *array_of_requests, MPI_Fint *index, MPI_Fint *flag, MPI_Fint *status, MPI_Fint *ierr) { *flag = 1; *index = 1; *ierr = MPI_SUCCESS; }
void F_FUNC(cancel)(MPI_Fint *request, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(request_free)(MPI_Fint *request, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }

/* Collectives */
void F_FUNC(allreduce)(void *sendbuf, void *recvbuf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *op, MPI_Fint *comm, MPI_Fint *ierr) { 
    *ierr = MPI_Allreduce(sendbuf, recvbuf, *count, MPI_Type_f2c(*datatype), MPI_Op_f2c(*op), MPI_Comm_f2c(*comm)); 
}
void F_FUNC(reduce)(void *sendbuf, void *recvbuf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *op, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *ierr) { 
    *ierr = MPI_Reduce(sendbuf, recvbuf, *count, MPI_Type_f2c(*datatype), MPI_Op_f2c(*op), *root, MPI_Comm_f2c(*comm)); 
}
void F_FUNC(bcast)(void *buffer, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *ierr) { 
    *ierr = MPI_Bcast(buffer, *count, MPI_Type_f2c(*datatype), *root, MPI_Comm_f2c(*comm)); 
}
void F_FUNC(gather)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *recvtype, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *ierr) { 
    *ierr = MPI_Gather(sendbuf, *sendcount, MPI_Type_f2c(*sendtype), recvbuf, *recvcount, MPI_Type_f2c(*recvtype), *root, MPI_Comm_f2c(*comm)); 
}
void F_FUNC(scatter)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *recvtype, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *ierr) { 
    *ierr = MPI_Scatter(sendbuf, *sendcount, MPI_Type_f2c(*sendtype), recvbuf, *recvcount, MPI_Type_f2c(*recvtype), *root, MPI_Comm_f2c(*comm)); 
}
void F_FUNC(allgather)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *recvtype, MPI_Fint *comm, MPI_Fint *ierr) { 
    *ierr = MPI_Allgather(sendbuf, *sendcount, MPI_Type_f2c(*sendtype), recvbuf, *recvcount, MPI_Type_f2c(*recvtype), MPI_Comm_f2c(*comm)); 
}
void F_FUNC(alltoall)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *recvtype, MPI_Fint *comm, MPI_Fint *ierr) { 
    *ierr = MPI_Alltoall(sendbuf, *sendcount, MPI_Type_f2c(*sendtype), recvbuf, *recvcount, MPI_Type_f2c(*recvtype), MPI_Comm_f2c(*comm)); 
}
void F_FUNC(barrier)(MPI_Fint *comm, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(reduce_scatter)(void *sendbuf, void *recvbuf, MPI_Fint *recvcounts, MPI_Fint *datatype, MPI_Fint *op, MPI_Fint *comm, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(ibcast)(void *buffer, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(ireduce_scatter)(void *sendbuf, void *recvbuf, MPI_Fint *recvcounts, MPI_Fint *datatype, MPI_Fint *op, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { 
    *request = 0; 
    *ierr = MPI_SUCCESS; 
}
/* Packing */
void F_FUNC(pack)(void *inbuf, MPI_Fint *incount, MPI_Fint *datatype, void *outbuf, MPI_Fint *outsize, MPI_Fint *position, MPI_Fint *comm, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(unpack)(void *inbuf, MPI_Fint *insize, MPI_Fint *position, void *outbuf, MPI_Fint *outcount, MPI_Fint *datatype, MPI_Fint *comm, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(pack_size)(MPI_Fint *incount, MPI_Fint *datatype, MPI_Fint *comm, MPI_Fint *size, MPI_Fint *ierr) { *size = 0; *ierr = MPI_SUCCESS; }

/* Types */
void F_FUNC(type_contiguous)(MPI_Fint *count, MPI_Fint *oldtype, MPI_Fint *newtype, MPI_Fint *ierr) { *newtype = *oldtype; *ierr = MPI_SUCCESS; }
void F_FUNC(type_commit)(MPI_Fint *datatype, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }
void F_FUNC(type_free)(MPI_Fint *datatype, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }

/* Ops */
void F_FUNC(op_create)(void *user_fn, MPI_Fint *commute, MPI_Fint *op, MPI_Fint *ierr) { *op = 1; *ierr = MPI_SUCCESS; }
void F_FUNC(op_free)(MPI_Fint *op, MPI_Fint *ierr) { *ierr = MPI_SUCCESS; }

void F_FUNC(iallgather)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *recvtype, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(iallgatherv)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcounts, MPI_Fint *displs, MPI_Fint *recvtype, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(iallreduce)(void *sendbuf, void *recvbuf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *op, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(ialltoall)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *recvtype, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(ialltoallv)(void *sendbuf, MPI_Fint *sendcounts, MPI_Fint *sdispls, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcounts, MPI_Fint *rdispls, MPI_Fint *recvtype, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(ialltoallw)(void *sendbuf, MPI_Fint *sendcounts, MPI_Fint *sdispls, MPI_Fint *sendtypes, void *recvbuf, MPI_Fint *recvcounts, MPI_Fint *rdispls, MPI_Fint *recvtypes, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(iexscan)(void *sendbuf, void *recvbuf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *op, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(igather)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *recvtype, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(igatherv)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcounts, MPI_Fint *displs, MPI_Fint *recvtype, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(ireduce)(void *sendbuf, void *recvbuf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *op, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(iscan)(void *sendbuf, void *recvbuf, MPI_Fint *count, MPI_Fint *datatype, MPI_Fint *op, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(iscatter)(void *sendbuf, MPI_Fint *sendcount, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *recvtype, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(iscatterv)(void *sendbuf, MPI_Fint *sendcounts, MPI_Fint *displs, MPI_Fint *sendtype, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *recvtype, MPI_Fint *root, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(ibarrier)(MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }
void F_FUNC(ireduce_scatter_block)(void *sendbuf, void *recvbuf, MPI_Fint *recvcount, MPI_Fint *datatype, MPI_Fint *op, MPI_Fint *comm, MPI_Fint *request, MPI_Fint *ierr) { *request = 0; *ierr = MPI_SUCCESS; }