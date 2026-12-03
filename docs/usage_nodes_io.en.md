[简体中文](usage_nodes_io.md) | **English**

# Unified Node I/O

[Back to README](../README.en.md)

## Unified fops

Controllers and devices use the same table:

```c
typedef struct {
    int (*init)(elib_drv_node_t *node);
    int (*deinit)(elib_drv_node_t *node);
    int (*open)(elib_drv_node_t *node, uint32_t flags);
    int (*close)(elib_drv_node_t *node);
    int (*read)(elib_drv_node_t *node, uint32_t ext, void *buf, size_t len);
    int (*write)(elib_drv_node_t *node, uint32_t ext, const void *buf,
                 size_t len);
    int (*ioctl)(elib_drv_node_t *node, uint32_t cmd, void *arg);
} elib_drv_fops_t;
```

Every hook is optional. Driver private data lives in the node `ctx` and is
retrieved with `elib_drv_node_ctx(node)`.

## Automatic Init

`elib_drv_init_tree()` calls each node's `fops->init` once, if present:

- A controller is initialized before its dependent nodes; a shared controller
  is initialized once.
- One node gets exactly one init call per init run.
- A deinit/re-init cycle calls init again, so fops must be idempotent.
- On failure the original error is returned and successfully initialized nodes
  are deinitialized in reverse order.

## open / close

- `open/close` are **optional**; they only call fops->open/close, maintain the
  reference count and handle `ELIB_DRV_DEV_F_EXCLUSIVE`.
- The first open calls fops->open; the last close calls fops->close.
- read/write/ioctl work without a prior open, suitable for drivers whose init
  already brings the hardware up.
- Opening an already-open exclusive node returns `-BUSY`.

## Access Flags

Next to `EXCLUSIVE`, `options.flags` carries three **access bits**, orthogonal
to `EXCLUSIVE`:

| Bit | Operation allowed |
|-----|-------------------|
| `ELIB_DRV_DEV_F_READABLE` | `elib_drv_read()` |
| `ELIB_DRV_DEV_F_WRITABLE` | `elib_drv_write()` |
| `ELIB_DRV_DEV_F_IOCTL` | `elib_drv_ioctl()` (control / execute) |

Rules:

- **No access bit declared = unrestricted** (`flags = 0` and `EXCLUSIVE`-only
  trees keep their old behaviour).
- As soon as any access bit is set the node switches to an **allow-list**: only
  the set operations pass.
- A denied call returns `-ELIB_DRV_ERR_ACCESS` **before the node lock is
  taken**; it never calls fops and never logs, so it cannot block and is safe to
  return from an ISR.
- Precedence: invalid argument `-INVALID_PARAM` > permission `-ACCESS` >
  missing hook `-NOT_SUPPORTED`.
- `open/close` are ownership/reference counting only and are **not gated**.
- **Why ioctl needs its own bit**: ioctl is the control plane (reset, erase,
  baud/bus reconfiguration, power); it is strictly more powerful than plain
  read/write, and without its own bit a "read-only" node could still be changed
  by one ioctl.
- init rejects any bit outside `ELIB_DRV_DEV_F_MASK` (`-INVALID_PARAM`), so a
  typo cannot degrade into "no permission declared = unrestricted".

Example:

```c
static const elib_drv_dt_node_t sensor = {
    .name = "sensor",
    .options = {
        .fops  = &sensor_fops,
        .ctx   = &sensor_cfg,
        .flags = ELIB_DRV_DEV_F_READABLE,   /* read-only */
    },
};

/* read() succeeds; write()/ioctl() return -ELIB_DRV_ERR_ACCESS */
```

## read / write / ioctl

```c
int elib_drv_read(elib_drv_node_t *node, uint32_t ext,
                  void *buf, size_t len);
int elib_drv_write(elib_drv_node_t *node, uint32_t ext,
                   const void *buf, size_t len);
int elib_drv_ioctl(elib_drv_node_t *node, uint32_t cmd, void *arg);
```

- Work on any node; the framework dispatches through `node->dt->fops`.
- read/write call fops under the node lock; a result greater than len maps to
  `-ELIB_DRV_ERR_IO`.
- Missing fops return `-ELIB_DRV_ERR_NOT_SUPPORTED`.
- `buf == NULL && len != 0` returns `-INVALID_PARAM`.
- A node with `lock_disabled = 1` takes **no lock at all**, so the call never
  blocks and never logs, and may be made from an ISR; see
  [usage_porting](usage_porting.en.md#interrupts-isr) for the lock and
  concurrency rules.

## The ext Target Selector

`ext` is a bus agnostic target selector passed to fops untouched:

| Bus | Meaning of `ext` | Example |
|-----|------------------|---------|
| i2c | device address (7/8 bit) | `elib_drv_read(i2c, 0x50, buf, len)` |
| spi | chip-select index | `elib_drv_write(spi, 1u, buf, len)` |
| RS-485 | slave address | `elib_drv_read(bus, 3u, buf, len)` |
| UART / bare ADC / GPIO | no target | `ELIB_DRV_EXT_DEFAULT` |

- `#define ELIB_DRV_EXT_DEFAULT 0u` means "no target selection: use the
  driver's default".
- The framework does **not** validate, convert or log it (read/write are never
  logged anyway); the driver decides what is legal.
- The framework keeps **no target state between calls**: every call carries its
  own `ext`, so "select target + transfer" always happens inside one lock hold
  and is never interrupted by another caller (including application code
  talking directly to the controller).
- A driver that ignores `ext` simply writes `(void)ext;`.

## Device Forwarding to a Controller

A device driver looks up its configured controller by name and calls the same
I/O API:

```c
static int sensor_read(elib_drv_node_t *node, uint32_t ext, void *buf,
                       size_t len)
{
    sensor_cfg_t *cfg = (sensor_cfg_t *)elib_drv_node_ctx(node);
    elib_drv_node_t *ctrl =
        elib_drv_node_find(elib_drv_node_controller_name(node));

    (void)ext;                  /* target comes from this device's cfg */
    if (ctrl == NULL) {
        return -ELIB_DRV_ERR_NOT_FOUND;
    }
    /* pass our own address as ext to the controller */
    return elib_drv_read(ctrl, cfg->addr, buf, len);
}
```

- The framework takes the controller node lock around the nested
  `elib_drv_read(ctrl, ...)`.
- Ordering is `device lock -> controller lock`; the reverse is forbidden.
- A device must not call SPI/I2C low-level functions directly; controller type
  details belong in controller fops.
- Because the target travels in `ext`, the controller driver needs no "current
  device" state in its ctx, so several devices on one controller can run
  concurrently without overwriting each other's target.

## Direct Controller Access

A UART, bare ADC, GPIO and similar nodes are driven directly:

```c
elib_drv_node_t *uart = elib_drv_node_find("uart0");

(void)elib_drv_open(uart, 0u);
(void)elib_drv_write(uart, ELIB_DRV_EXT_DEFAULT, "AT\r\n", 4u);
(void)elib_drv_close(uart);
```

A UART has no target, so it passes `ELIB_DRV_EXT_DEFAULT`. Application code
may also reach a controller that has devices mounted (for example
`elib_drv_read(i2c, 0x68, buf, len)`); it shares the controller lock with
device forwarding, and each side's `ext` never interferes with the other.

This uses the same API and the same controller lock as device forwarding.

## Handles and Device IDs

After init the same node can be reached in two equivalent ways:

| Way | Resolve API | Hot-path use | When |
|-----|-------------|--------------|------|
| Cache the handle | `elib_drv_node_find(name)` | use the returned `elib_drv_node_t *` | long-lived in app/driver code |
| Cache the device id | `elib_drv_node_id(name, &id)` | `elib_drv_node_by_id(id)` | id in config tables/structs; ISR read-only friendly |

- A device id is the handle array index filled by `init_tree` (0 …
  `node_count-1`), DFS pre-order over **enabled nodes only**. It dies with
  `deinit`; re-initializing the same tree reproduces the same values, but never
  treat it as a compile-time constant -- disabling a node shifts every later id.
- Both paths address the **same handle object**: `elib_drv_node_by_id(id)`
  equals `elib_drv_node_find(name)`.
- `elib_drv_node_id()` is a **linear lookup** (the same loop as `node_find`);
  only `by_id()` is O(1).
- Uniform invalid values: `NULL` for pointers, `0` for counts and
  `ELIB_DRV_NODE_ID_INVALID` (`UINT32_MAX`, the family's `-1` in unsigned form)
  for device ids. Every `elib_drv_node_id()` failure writes that value;
  `elib_drv_node_by_id(ELIB_DRV_NODE_ID_INVALID)` returns `NULL`.

### Hot path: lazy caching

**Rule**: resolve the name once -- eagerly at start-up or lazily on first use --
and use only the cache on every I/O.

Handle cache:

```c
static elib_drv_node_t *s_i2c;      /* NULL = not resolved yet */

static elib_drv_node_t *i2c_get(void)
{
    if (s_i2c == NULL) {            /* lazy: the first call does the lookup */
        s_i2c = elib_drv_node_find("i2c1");
    }
    return s_i2c;                   /* every later call is a pointer read */
}
```

Device id cache (the invalid sentinel is the "not resolved yet" marker):

```c
static uint32_t s_i2c_id = ELIB_DRV_NODE_ID_INVALID;

static elib_drv_node_t *i2c_get(void)
{
    if (s_i2c_id == ELIB_DRV_NODE_ID_INVALID &&
        elib_drv_node_id("i2c1", &s_i2c_id) != 0) {
        return NULL;                /* failure keeps the id invalid */
    }
    return elib_drv_node_by_id(s_i2c_id);
}
```

- **Invalidation**: `elib_drv_deinit()` invalidates every handle and id, so the
  application must clear its caches -- a `drv_cache_reset()` on the deinit path
  that sets handles to `NULL` and ids to `ELIB_DRV_NODE_ID_INVALID` is the
  recommended pattern. After a re-init with a changed tree/`status` an old id may
  point at another node, so **never reuse it**.
- **Concurrency/ISR**: the lookup APIs are read-only and may run concurrently in
  tasks, but the **first write into a cache variable is not thread safe**. Fill
  it before the scheduler starts or protect it with an application mutex; **never
  do the first lazy resolve from an ISR** -- an ISR only reads a cache that is
  already filled.
- **Forwarding path**: a device driver should prefer the already resolved
  `elib_drv_node_controller(node)` over calling
  `elib_drv_node_find(elib_drv_node_controller_name(node))` on every I/O.

## Explicit Locking

A driver that needs to group several controller operations can lock explicitly:

```c
if (elib_drv_node_lock(ctrl, 100u) != 0) {
    return -ELIB_DRV_ERR_LOCK;
}
/* call low-level/controller operations here; do not call elib_drv_read(ctrl)
 * or another API that would lock the same node again */
(void)elib_drv_node_unlock(ctrl);
```

`elib_drv_read/write/ioctl` lock the node themselves; do not call them while
already holding the same node lock. On a node with `lock_disabled = 1`,
`node_lock()/unlock()` are no-ops returning 0, so neither self-deadlock nor
blocking can happen there.

## Errors and Return Values

| Case | Return |
|------|--------|
| manager not initialized | `-NOT_INITIALIZED` |
| invalid node/fops argument | `-INVALID_PARAM` |
| missing fops hook | `-NOT_SUPPORTED` |
| lock timeout/failure | `-LOCK` |
| close of an unopened node | `-NOT_OPEN` |
| read/write driver result > len | `-IO` |
| node/controller lookup failure | `-NOT_FOUND` / `-INVALID_PARAM` at init |
| access bit denies the operation | `-ACCESS` (returned before the lock, fops not called) |
| device id resolution failure | `-NOT_FOUND` / `-INVALID_PARAM`; `out_id` becomes `ELIB_DRV_NODE_ID_INVALID` |
| illegal `ext` value | not validated by the framework; the driver returns its own error |
