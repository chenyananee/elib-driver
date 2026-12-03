/* elib_drv.h - lightweight MCU driver framework centered on a device tree
 *
 * Design rules:
 *  - The device tree is the only configuration source. Every tree node has a
 *    unique name, one fops table, one opaque void *ctx, an optional controller
 *    node name and optional children. Nodes do not have controller/device
 *    classes: a node with children can act as a controller, a node referring
 *    to another node is a device, and every node uses the same I/O API.
 *  - elib_drv_init_tree() walks the tree, fills user supplied node handles,
 *    creates one lock per node and calls fops->init automatically. A node's
 *    controller is initialized before the node itself.
 *  - Zero dynamic memory: the library never allocates. The caller owns the
 *    tree, the node handle array, fops tables, ctx objects and RTOS mutexes.
 *  - Unified I/O: open/close/read/write/ioctl address any node. A device
 *    driver obtains its controller with elib_drv_node_controller_name() and
 *    elib_drv_node_find(), then calls the same elib_drv_read/write/ioctl()
 *    on the controller node. read/write carry a bus agnostic `ext` selector
 *    that the controller driver interprets as it likes: i2c device address,
 *    spi chip-select index, RS-485 slave address, ... Because the target
 *    travels with every call, "select target + transfer" happens inside one
 *    lock hold and never races another caller.
 *  - One lock per node: init_tree creates it unless the node sets
 *    lock_disabled, in which case that node is never locked at any stage (no
 *    mutex_create, no lock/unlock, no mutex_destroy) and its read/write/ioctl
 *    may therefore run from an ISR. Locks are per node, so locked and
 *    lock_disabled nodes mix freely; but an ISR must only reach nodes whose
 *    ENTIRE forwarding chain is lock_disabled, otherwise it blocks on an upper
 *    node's mutex and deadlocks. All counts and flags use fixed width types
 *    (uint32_t/uint8_t); only status returns use int and byte lengths size_t.
 *  - Two equivalent node access paths after init: cache the runtime handle from
 *    node_find() (or node_by_id()), or resolve a name once to a device id
 *    (elib_drv_node_id(), the handle array index) and call node_by_id(). Name
 *    lookup is linear, so resolve once at start-up or lazily on first use and
 *    never per I/O. Invalid values are uniform: NULL for handles/pointers, 0
 *    for counts and ELIB_DRV_NODE_ID_INVALID for device ids.
 *  - Access control is configuration level: options.flags can declare READABLE,
 *    WRITABLE and IOCTL next to EXCLUSIVE. A node that declares none of the
 *    access bits stays unrestricted; otherwise a denied read/write/ioctl
 *    returns -ELIB_DRV_ERR_ACCESS before the node lock and the fops hook.
 *  - Optional printf style flow log, called outside the framework locks.
 */
#ifndef ELIB_DRV_H
#define ELIB_DRV_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELIB_DRV_VERSION "4.2.0"

/* A timeout VALUE the framework passes to the port verbatim. Whether it means
 * "wait forever" is entirely up to the port implementation -- the framework
 * never rewrites a timeout. */
#define ELIB_DRV_WAIT_FOREVER  UINT32_MAX

#define ELIB_DRV_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* Maximum tree nesting levels (root children are level 1). This is a depth
 * limit, NOT a limit on the number of children/device nodes: a controller may
 * have as many child devices as the handle array can hold. */
#define ELIB_DRV_DT_MAX_DEPTH 8

/* compile the flow log in (default) or out; -DELIB_DRV_LOG_ENABLE=0 strips
 * every log call and format string, the runtime API stays available */
#ifndef ELIB_DRV_LOG_ENABLE
#define ELIB_DRV_LOG_ENABLE 1
#endif

/* ---- error codes --------------------------------------------------------
 *
 * Every function returns int: 0 or a positive value on success (> 0 means
 * bytes for read/write, driver defined for ioctl), a negative value on
 * failure, where the value is always -(one of the codes below). Driver
 * private errors start at -ELIB_DRV_ERR_DRIVER_BASE - n. */
typedef enum {
    ELIB_DRV_OK = 0,
    ELIB_DRV_ERR_INVALID_PARAM,
    ELIB_DRV_ERR_NOT_INITIALIZED,
    ELIB_DRV_ERR_ALREADY_INIT,
    ELIB_DRV_ERR_ALREADY_EXIST,
    ELIB_DRV_ERR_NOT_FOUND,
    ELIB_DRV_ERR_NO_SLOT,
    ELIB_DRV_ERR_BUSY,
    ELIB_DRV_ERR_NOT_OPEN,
    ELIB_DRV_ERR_NOT_SUPPORTED,
    ELIB_DRV_ERR_LOCK,
    ELIB_DRV_ERR_TIMEOUT,
    ELIB_DRV_ERR_IO,
    ELIB_DRV_ERR_ACCESS,          /* operation not permitted by options.flags */
    ELIB_DRV_ERR_DRIVER_BASE = 0x100
} elib_drv_err_t;

/* ---- optional flow log --------------------------------------------------
 *
 * A printf style callback: register printf itself, a UART logger, RTT, ...
 * The framework calls it outside its locks, only when it is not NULL, and
 * ignores the return value. It may be called from several tasks concurrently,
 * so the callback must be thread safe. It must not call any elib_drv_*
 * function. NULL disables logging.
 *
 * elib_drv_set_log() also selects the line ending appended to every record:
 * 0 = none, 1 = '\n' (recommended default), 2 = "\r\n". The callback receives
 * the complete line. The setting is kept across init/deinit. */
typedef int (*elib_drv_log_fn)(const char *fmt, ...);

#define ELIB_DRV_LOG_NEWLINE_NONE  0u
#define ELIB_DRV_LOG_NEWLINE_LF    1u
#define ELIB_DRV_LOG_NEWLINE_CRLF  2u

int elib_drv_set_log(elib_drv_log_fn fn, uint32_t newline);

/* ---- unified node fops -------------------------------------------------- */

struct elib_drv_node;
typedef struct elib_drv_node elib_drv_node_t;

typedef struct {
    int (*init)(elib_drv_node_t *node);                   /* optional */
    int (*deinit)(elib_drv_node_t *node);                 /* optional */
    int (*open)(elib_drv_node_t *node, uint32_t flags);   /* optional */
    int (*close)(elib_drv_node_t *node);                  /* optional */
    int (*read)(elib_drv_node_t *node, uint32_t ext,
                void *buf, size_t len);                        /* optional */
    int (*write)(elib_drv_node_t *node, uint32_t ext,
                 const void *buf, size_t len);                 /* optional */
    int (*ioctl)(elib_drv_node_t *node, uint32_t cmd, void *arg);
} elib_drv_fops_t;

/* ---- device tree (const data, normally in flash) -----------------------
 *
 * Outer fields:
 *  - name: globally unique, required; the key for find/controller references.
 *  - status: ELIB_DRV_STATUS_ENABLED (0, the default) or
 *    ELIB_DRV_STATUS_DISABLED. A disabled node is treated as if it did not
 *    exist: it is not counted, gets no handle, is never initialized or locked,
 *    node_find() returns NULL and node_foreach() skips it. Disabling a node
 *    also disables its whole subtree.
 *  - children/child_count: any node may have children; a node acting as a
 *    controller should list its devices here. Depth is limited by
 *    ELIB_DRV_DT_MAX_DEPTH.
 *
 * options:
 *  - controller: optional controller node name. If NULL and the node is a
 *    child of another node, that parent is the controller.
 *  - ctx: the only per-node user pointer. Hardware configuration and driver
 *    state both live behind it; the driver casts it to its own type.
 *  - lock_timeout_ms: passed VERBATIM to port->mutex_lock() on every lock
 *    take; the framework never rewrites it, so what 0 (or
 *    ELIB_DRV_WAIT_FOREVER) means is the port's decision -- on FreeRTOS 0
 *    ticks is non-blocking, not "forever". Ignored when lock_disabled is set.
 *  - lock_disabled: nonzero = this node is NEVER locked. init skips
 *    mutex_create, every I/O call skips lock/unlock, node_lock()/node_unlock()
 *    become no-ops returning 0, and deinit skips mutex_destroy. This is what
 *    makes a node usable from an ISR. It only affects this node: an ISR that
 *    forwards to an upper node still needs that upper node to be lock_disabled
 *    too, otherwise it deadlocks on the upper mutex. */
#define ELIB_DRV_STATUS_ENABLED  0u
#define ELIB_DRV_STATUS_DISABLED 1u

typedef struct {
    const elib_drv_fops_t *fops;      /* optional */
    void          *ctx;               /* hardware config/state, driver casts */
    const char    *controller;        /* optional controller node name */
    uint32_t       flags;             /* ELIB_DRV_DEV_F_*: EXCLUSIVE + access bits */
    uint32_t       lock_timeout_ms;   /* passed through to the port verbatim */
    uint8_t        lock_disabled;     /* nonzero: never lock this node (ISR) */
} elib_drv_dt_options_t;

typedef struct elib_drv_dt_node {
    const char    *name;              /* globally unique, required */
    uint8_t        status;            /* ELIB_DRV_STATUS_*; 0 = enabled */
    const struct elib_drv_dt_node *children;
    uint32_t       child_count;
    elib_drv_dt_options_t options;
} elib_drv_dt_node_t;

typedef struct {
    const elib_drv_dt_node_t *children;   /* root nodes */
    uint32_t                  child_count;
} elib_drv_dt_t;

/* ---- runtime node handle ------------------------------------------------
 *
 * One handle per tree node. The caller supplies an array of handles to
 * elib_drv_init_tree(); the framework fills it. All fields are maintained by
 * the framework and must be treated as read only. */
struct elib_drv_node {
    const elib_drv_dt_node_t *dt;
    elib_drv_node_t          *controller;   /* resolved controller, or NULL */
    void                     *lock;
    uint32_t                  child_count;
    uint32_t                  open_count;
    uint32_t                  init_order;   /* 1..N after successful init */
    uint8_t                   init_state;   /* framework internal */
};

/* ---- RTOS port: the only piece that needs porting ----------------------
 *
 * A NULL port disables locking (bare metal, single threaded). When a port is
 * given all four callbacks are required. mutex_lock returns 0 on success and
 * a negative value on timeout/failure; the framework maps that to
 * -ELIB_DRV_ERR_LOCK. The framework never allocates, so the port owns the
 * mutex storage. The port object and every node lock must outlive the manager.
 */
typedef struct {
    void *(*mutex_create)(const char *name);
    void  (*mutex_destroy)(void *mutex);
    int   (*mutex_lock)(void *mutex, uint32_t timeout_ms);
    int   (*mutex_unlock)(void *mutex);
} elib_drv_port_t;

/* ---- node flags (options.flags) ----------------------------------------
 *
 * EXCLUSIVE is orthogonal to the access bits (it only gates open()).
 * Access model:
 *  - no access bit set: the node is unrestricted (legacy trees keep working)
 *  - any access bit set: allow-list -- read/write/ioctl pass only when their
 *    own bit is set, otherwise they return -ELIB_DRV_ERR_ACCESS before the
 *    node lock is taken and before any fops hook runs
 * open/close are not gated by the access bits. ELIB_DRV_DEV_F_MASK is every
 * defined bit; init rejects a flags value with any other bit set. */
#define ELIB_DRV_DEV_F_EXCLUSIVE (1u << 0)
#define ELIB_DRV_DEV_F_READABLE  (1u << 1)
#define ELIB_DRV_DEV_F_WRITABLE  (1u << 2)
#define ELIB_DRV_DEV_F_IOCTL     (1u << 3)
#define ELIB_DRV_DEV_F_ACCESS_MASK \
    (ELIB_DRV_DEV_F_READABLE | ELIB_DRV_DEV_F_WRITABLE | ELIB_DRV_DEV_F_IOCTL)
#define ELIB_DRV_DEV_F_MASK \
    (ELIB_DRV_DEV_F_EXCLUSIVE | ELIB_DRV_DEV_F_ACCESS_MASK)

#define ELIB_DRV_IOC(group, nr) \
    ((((uint32_t)(group) & 0xFFu) << 8) | ((uint32_t)(nr) & 0xFFu))

/* ext value meaning "no target selection: use the driver's default". The
 * framework never interprets ext -- it is passed through verbatim -- so a
 * driver is free to treat 0 as a real address when that is meaningful. */
#define ELIB_DRV_EXT_DEFAULT 0u

/* ---- invalid device id -------------------------------------------------
 *
 * The one integer sentinel of the library (the elib family's -1 in unsigned
 * form): valid ids are [0, node_count), so UINT32_MAX can never collide.
 * It is also the "not resolved yet" seed of a lazily cached id:
 *
 *     static uint32_t id = ELIB_DRV_NODE_ID_INVALID;
 *
 * Do not add a second, differently-valued id/index sentinel. */
#define ELIB_DRV_NODE_ID_INVALID UINT32_MAX

/* ---- manager ----------------------------------------------------------- */

/* Count all ENABLED nodes of a tree. Can be called before init, for example to
 * size the handle array. Disabled nodes and their whole subtree are skipped.
 * Returns 0 and sets *out_count on success. An empty (or all-disabled) tree
 * yields 0. Returns -INVALID_PARAM for NULL arguments, inconsistent children
 * pointers/counts, or a tree deeper than ELIB_DRV_DT_MAX_DEPTH. */
int elib_drv_dt_node_count(const elib_drv_dt_t *tree, uint32_t *out_count);

/* Initialize from the tree. nodes/node_capacity is the caller supplied handle
 * array; capacity must be >= the tree node count (see dt_node_count()).
 * Every node is initialized automatically, controller before dependent node.
 * Nodes with lock_disabled get no lock; every other node gets one.
 * fops->init may be called again after a deinit/re-init cycle, so fops must be
 * idempotent. */
int elib_drv_init_tree(const elib_drv_port_t *port,
                       const elib_drv_dt_t *tree,
                       elib_drv_node_t *nodes,
                       uint32_t node_capacity);
int elib_drv_deinit(void);

/* Find by node name. Returns NULL when not initialized or not found. */
elib_drv_node_t *elib_drv_node_find(const char *name);

/* Resolve a node name to its device id: the node's index in the caller
 * supplied handle array (0 .. node_count-1), DFS order over ENABLED nodes
 * only. The id is stable while the manager stays initialized and is what
 * elib_drv_node_by_id() expects. Requires an initialized manager.
 *
 * Name lookup is linear, exactly like elib_drv_node_find(): resolve once
 * (at start-up or lazily on first use) and cache the id or the handle --
 * never look a name up in an I/O path.
 *
 * Every failure writes ELIB_DRV_NODE_ID_INVALID through out_id when out_id
 * is not NULL: -INVALID_PARAM for a NULL name or out_id, -NOT_INITIALIZED
 * before init_tree, -NOT_FOUND for an unknown, empty or disabled name.
 * Returns 0 on success and writes the valid id. */
int elib_drv_node_id(const char *name, uint32_t *out_id);

/* Get the node handle for a device id resolved by elib_drv_node_id().
 * Returns NULL when the manager is not initialized or id >= node_count, so
 * ELIB_DRV_NODE_ID_INVALID is always rejected. The returned handle is the
 * exact object elib_drv_node_find() would return; both access paths are
 * equivalent. O(1). */
elib_drv_node_t *elib_drv_node_by_id(uint32_t id);

/* Walk every node in tree order. A non-zero return from fn stops the walk and
 * is returned as is. fn must not init/deinit the manager. */
int elib_drv_node_foreach(int (*fn)(elib_drv_node_t *node, void *arg),
                          void *arg);

/* ---- unified node I/O ---------------------------------------------------
 *
 * read/write/ioctl work on any initialized node, with or without open(). A
 * device driver may therefore find its controller and call elib_drv_read() on
 * it directly. open/close are optional per node and only invoke fops->open/
 * fops->close plus the EXCLUSIVE flag handling.
 *
 * `ext` is a bus agnostic target selector passed through to fops untouched:
 * i2c uses it for the device address, spi for the chip-select index, RS-485
 * for the slave address; a bus without targets passes ELIB_DRV_EXT_DEFAULT.
 * The framework does not validate it, does not log it, and keeps no state
 * between calls -- so a device driver forwards its own configured address
 * down to the controller and "select target + transfer" is always a single
 * lock hold, never racing another caller.
 *
 * read/write require buf != NULL when len != 0; a driver result larger than
 * len is mapped to -IO. Missing fops hooks return -NOT_SUPPORTED.
 *
 * Access flags (options.flags): when a node declares any access bit, the
 * matching operation must be set or the call returns -ELIB_DRV_ERR_ACCESS
 * before the node lock is taken and before the fops hook is consulted. The
 * check therefore never blocks, and ACCESS outranks NOT_SUPPORTED while
 * INVALID_PARAM outranks both. Nodes with no access bit set stay unrestricted
 * for compatibility. See the ELIB_DRV_DEV_F_* block above.
 *
 * ISR use: only nodes with lock_disabled may be touched from an interrupt.
 * There the lock is skipped entirely, so read/write/ioctl never block and
 * produce no log record. Allowed in an ISR: read/write/ioctl, node_find(),
 * of_*() and the accessors (all read only). Forbidden: open/close, init/deinit
 * (they log and rewrite the manager) and any call that would reach a locked
 * node -- the whole forwarding chain must be lock_disabled. The fops of such
 * a node must provide their own ISR safety (lock-free ring, irq mask inside
 * the driver). */
int elib_drv_open(elib_drv_node_t *node, uint32_t flags);
int elib_drv_close(elib_drv_node_t *node);
int elib_drv_read(elib_drv_node_t *node, uint32_t ext,
                  void *buf, size_t len);
int elib_drv_write(elib_drv_node_t *node, uint32_t ext,
                   const void *buf, size_t len);
int elib_drv_ioctl(elib_drv_node_t *node, uint32_t cmd, void *arg);

/* Explicit node lock, for drivers that need to group several operations on a
 * controller. The same lock is taken by framework I/O. timeout_ms is passed to
 * the port unchanged (0 is NOT rewritten to WAIT_FOREVER). On a lock_disabled
 * node (or with a NULL port) this is a no-op that returns 0. */
int elib_drv_node_lock(elib_drv_node_t *node, uint32_t timeout_ms);
int elib_drv_node_unlock(elib_drv_node_t *node);

/* ---- accessors ---------------------------------------------------------- */

const char *elib_drv_node_name(const elib_drv_node_t *node);
void       *elib_drv_node_ctx(const elib_drv_node_t *node);
elib_drv_node_t *elib_drv_node_controller(const elib_drv_node_t *node);
const char *elib_drv_node_controller_name(const elib_drv_node_t *node);
uint32_t    elib_drv_node_open_count(const elib_drv_node_t *node);
uint32_t    elib_drv_node_child_count(const elib_drv_node_t *node);

/* ---- of style tree queries ---------------------------------------------
 *
 * elib_drv_of_find() requires an initialized manager and returns the const
 * tree node, not the runtime handle. The *_config functions are NULL safe. */
const elib_drv_dt_node_t *elib_drv_of_find(const char *name);
const void *elib_drv_of_config(const elib_drv_dt_node_t *dt);
const char *elib_drv_of_name(const elib_drv_dt_node_t *dt);
const char *elib_drv_of_controller(const elib_drv_dt_node_t *dt);
const elib_drv_dt_node_t *elib_drv_of_children(
    const elib_drv_dt_node_t *dt, uint32_t *child_count);

#ifdef __cplusplus
}
#endif

#endif /* ELIB_DRV_H */
