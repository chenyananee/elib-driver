[简体中文](usage_porting.md) | **English**

# RTOS Porting

[Back to README](../README.en.md)

The framework is RTOS agnostic; the only thing to port is the four mutex
callbacks of `elib_drv_port_t`. `port == NULL` means single-threaded bare metal
and no locks are created.

```c
typedef struct {
    void *(*mutex_create)(const char *name);
    void  (*mutex_destroy)(void *mutex);
    int   (*mutex_lock)(void *mutex, uint32_t timeout_ms);
    int   (*mutex_unlock)(void *mutex);
} elib_drv_port_t;
```

- All four callbacks are required; a missing one makes init return
  `-INVALID_PARAM`.
- `mutex_lock` returns 0 on success and a negative value on timeout/failure;
  the framework maps it to `-ELIB_DRV_ERR_LOCK`.
- **Timeouts are passed through verbatim**: both `lock_timeout_ms` and the
  `timeout_ms` of `elib_drv_node_lock()` go straight to `mutex_lock` and the
  framework never rewrites them. Whether 0 blocks, and whether
  `ELIB_DRV_WAIT_FOREVER` means "wait forever", is entirely the port's
  interpretation -- on FreeRTOS 0 ticks is non-blocking.
- The framework does not allocate lock objects; the pointer returned by
  `mutex_create` is stored and passed to `mutex_destroy` during deinit.
- One lock is created per tree node except `lock_disabled` ones.

## FreeRTOS

```c
static void *port_create(const char *name)
{
    (void)name;
    return (void *)xSemaphoreCreateMutex();
}

static void port_destroy(void *m)
{
    vSemaphoreDelete((SemaphoreHandle_t)m);
}

static int port_lock(void *m, uint32_t timeout_ms)
{
    TickType_t ticks = (timeout_ms == ELIB_DRV_WAIT_FOREVER)
                           ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return (xSemaphoreTake((SemaphoreHandle_t)m, ticks) == pdTRUE) ? 0 : -1;
}

static int port_unlock(void *m)
{
    return (xSemaphoreGive((SemaphoreHandle_t)m) == pdTRUE) ? 0 : -1;
}

static const elib_drv_port_t port = {
    port_create, port_destroy, port_lock, port_unlock
};
```

A zero-heap version uses `xSemaphoreCreateMutexStatic` with
`StaticSemaphore_t` arrays.

## CMSIS-RTOS2

```c
static void *port_create(const char *name)
{
    (void)name;
    return (void *)osMutexNew(NULL);
}

static void port_destroy(void *m)
{
    (void)osMutexDelete((osMutexId_t)m);
}

static int port_lock(void *m, uint32_t timeout_ms)
{
    uint32_t ticks = (timeout_ms == ELIB_DRV_WAIT_FOREVER)
                         ? osWaitForever : timeout_ms;
    return (osMutexAcquire((osMutexId_t)m, ticks) == osOK) ? 0 : -1;
}

static int port_unlock(void *m)
{
    return (osMutexRelease((osMutexId_t)m) == osOK) ? 0 : -1;
}
```

## Bare Metal / Single Thread

```c
elib_drv_init_tree(NULL, &tree, nodes, node_capacity);
```

A NULL port creates no locks, the lock helper always succeeds, and node lock
timeouts are ignored. Logging remains usable.

## Lock Rules

- One lock per node; `read/write/ioctl/open/close` call fops under the node lock.
- Device-to-controller forwarding uses `device lock -> controller lock`; the
  reverse order is forbidden.
- A node's fops must not call `elib_drv_*` I/O on the same node; the lock is not
  recursive.
- `elib_drv_node_lock()` is for grouping several low-level controller operations
  inside a driver; do not call framework I/O that locks the same node while
  holding it.
- A tree node with `lock_disabled = 1` is never locked at any stage (see below);
  every other node stays task-context only.

## Interrupts (ISR)

With an RTOS port a mutex **must not be taken from an interrupt**: if a task
holds the node lock and the ISR preempts and takes the same lock it deadlocks.
With `port == NULL` (bare metal) there are no locks at all, so this section does
not apply.

The fix is to mark the nodes you touch from an ISR with `lock_disabled = 1`:

```c
{
    .name    = "log_uart",
    .status  = ELIB_DRV_STATUS_ENABLED,
    .options = {
        .fops            = &log_fops,
        .ctx             = &log_cfg,
        .lock_timeout_ms = 100u,
        .lock_disabled   = 1u,
    },
},
```

Such a node never touches a lock at **any** stage:

- init skips `mutex_create` (`node->lock` stays NULL) and deinit skips
  `mutex_destroy`;
- `read/write/ioctl` neither lock nor unlock, so they never block and produce
  **no log record**;
- `elib_drv_node_lock()/unlock()` are no-ops returning 0.

### Allowed / forbidden

| Operation | In an ISR |
|-----------|-----------|
| `elib_drv_read/write/ioctl()` on a `lock_disabled` node | allowed, no lock, no log |
| `elib_drv_node_find()`, `elib_drv_node_id()`, `elib_drv_node_by_id()`, `elib_drv_of_*()`, `*_name/ctx/controller` | allowed (read-only data plus initialized manager fields; 3.x has no runtime registration, so there is no concurrent write) |
| `elib_drv_node_lock()/unlock()` on a `lock_disabled` node | allowed, no-op |
| `elib_drv_open()/close()` | forbidden, they call the printf-style log |
| `elib_drv_init_tree()/deinit()` | forbidden, they rewrite the manager and log |
| `elib_drv_node_lock()` on a **locked** node | forbidden, it would block |
| a forwarding chain that reaches a **locked** node | forbidden, deadlock on the upper mutex |

**Never do the first lazy resolve from an ISR**: the lookup APIs are read-only,
but writing the result into an application cache variable is not interrupt safe;
fill the cache before the scheduler starts or in task context and let the ISR
read it.

### Mixed lock-chain rules

Locks are per node and `lock == NULL` short-circuits every lock path, so locked
and `lock_disabled` nodes mix freely at framework level: locked nodes keep
creating/taking/releasing their mutex, lock-free nodes never touch one. For a
"device (leaf) -> controller (upper)" forwarding chain:

| Device | Controller | Task context | ISR context |
|---|---|---|---|
| locked | locked | `device lock -> controller lock`, normal | deadlock |
| lock-free | locked | device fops run unlocked; the controller still locks on forwarding, so **several devices sharing the bus stay serialised** (recommended for task-only devices) | deadlock on the controller lock |
| lock-free | lock-free | entirely up to the fops | **the only ISR-safe combination** |
| locked | lock-free | each device holds only its own lock while the controller does not serialise, so **the shared bus loses protection** | deadlock |

Key points:

- **The layer that must be serialised is the shared one** (controller/bus); keep
  it locked so several devices on one bus remain serialised by the framework.
- A lock-free device node is no longer serialised at device level: if its fops
  forwards several times (write register then read), another caller may slip in
  between -- the framework only holds the lock for a single call.
- **If any node on the chain is entered from an ISR, the whole chain must be
  `lock_disabled`**, otherwise the call blocks on an upper mutex; bus
  serialisation then becomes the driver's job (lock-free ring, irq mask inside
  the driver).
- `lock_disabled` affects only that node, never its parent or children.

### The fops' own ISR-safety duty

The framework provides no serialisation at all for a `lock_disabled` node, so
its fops must guarantee interrupt safety themselves: register access only, or a
lock-free ring / irq mask inside the driver when sharing data with tasks. The
framework cannot detect an ISR, so calling `open/close/init/deinit` from one is
avoided by convention rather than rejected at run time.

## Suggested Init Order

1. Call `elib_drv_init_tree()` before the scheduler starts or from a safe boot
   task.
2. After init, tasks obtain handles with `elib_drv_node_find()` (or resolve a
   device id and use `elib_drv_node_by_id()`) and perform I/O; resolve once and
   cache, never per I/O.
3. Stop application work, then call `elib_drv_deinit()` after all node
   `open_count` values reach zero.
