**简体中文** | [English](usage_porting.en.md)

# RTOS 移植

[返回 README](../README.md)

框架与 RTOS 解耦，唯一需要移植的是 `elib_drv_port_t` 四个互斥量回调。
`port == NULL` 即单线程裸机，不创建锁。

```c
typedef struct {
    void *(*mutex_create)(const char *name);
    void  (*mutex_destroy)(void *mutex);
    int   (*mutex_lock)(void *mutex, uint32_t timeout_ms);
    int   (*mutex_unlock)(void *mutex);
} elib_drv_port_t;
```

- 四个回调必须同时提供；缺一个 init 返回 `-INVALID_PARAM`。
- `mutex_lock` 成功返回 0，超时/失败返回负数；框架映射为
  `-ELIB_DRV_ERR_LOCK`。
- **超时值原样透传**：`lock_timeout_ms` 与 `elib_drv_node_lock()` 的
  `timeout_ms` 都直接交给 `mutex_lock`，框架不改写。0 是阻塞还是非阻塞、
  `ELIB_DRV_WAIT_FOREVER` 是否等于"永远等待"，完全由 port 自己解释——
  FreeRTOS 下 0 ticks 就是非阻塞。
- 框架不分配锁对象；`mutex_create` 返回的指针由框架保存，deinit 时调用
  `mutex_destroy`。
- 除 `lock_disabled = 1` 的节点外，每个树节点创建一把锁。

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

零堆版本用 `xSemaphoreCreateMutexStatic` 配 `StaticSemaphore_t` 数组。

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

## 裸机/单线程

```c
elib_drv_init_tree(NULL, &tree, nodes, node_capacity);
```

`NULL` port 不创建锁、锁助手直接返回成功；节点锁超时字段被忽略。日志仍可
独立使用。

## 锁规则

- 每个节点一把锁；`read/write/ioctl/open/close` 在节点锁内调用 fops。
- device 转发 controller 时顺序为 `device 锁 → controller 锁`，禁止反向。
- 同一节点 fops 内不得再调该节点的 `elib_drv_*` I/O（非递归锁会自锁）。
- `elib_drv_node_lock()` 只用于驱动内部显式组合多次底层操作；持有后不要再
  调会锁同一节点的框架 I/O。
- 树节点设 `lock_disabled = 1` 后该节点全程不建锁、不加锁、不放锁
  （见下节）；其余节点仍只允许任务上下文。

## 中断（ISR）

带 RTOS port 时，互斥量**不能在中断里阻塞**：任务持有节点锁、ISR 抢占后
再取同一把锁会死锁。`port == NULL`（裸机）本就无锁，不适用本节。

解法是把需要在中断里访问的节点配成 `lock_disabled = 1`：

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

该节点在**所有阶段**都不碰锁：

- init 不调用 `mutex_create`（`node->lock` 保持 NULL），deinit 不调
  `mutex_destroy`；
- `read/write/ioctl` 不加锁不放锁，因此不阻塞、也**不产生日志**；
- `elib_drv_node_lock()/unlock()` 是空操作，返回 0。

### 允许 / 禁止

| 操作 | ISR 内 |
|------|--------|
| `elib_drv_read/write/ioctl()`（`lock_disabled` 节点） | ✅ 允许，无锁无日志 |
| `elib_drv_node_find()`、`elib_drv_node_id()`、`elib_drv_node_by_id()`、`elib_drv_of_*()`、`*_name/ctx/controller` | ✅ 允许（只读常量数据与已初始化的 manager 字段；3.x 无运行时注册，无并发写） |
| `elib_drv_node_lock()/unlock()`（`lock_disabled` 节点） | ✅ 空操作 |
| `elib_drv_open()/close()` | ❌ 会调用 printf 风格日志 |
| `elib_drv_init_tree()/deinit()` | ❌ 改写 manager 且打日志 |
| 对**加锁节点**调用 `elib_drv_node_lock()` | ❌ 会阻塞 |
| 经由**加锁节点**的转发链 | ❌ 卡在上层锁上死锁 |

**首次懒加载不要放 ISR**：查找 API 本身只读，但把结果写进应用侧缓存变量不是
中断安全操作；缓存应在调度器启动前或任务上下文里填好，ISR 只读已填好的缓存。

### 混合锁链规则

锁按节点独立，`lock == NULL` 短路所有锁路径，所以加锁节点与 `lock_disabled`
节点混用在框架层面互不影响：加锁节点照常建锁/加锁/放锁，屏蔽锁节点全程
不碰锁。按"设备(叶子) → controller(上层)"转发链：

| 设备 | controller | 任务上下文 | ISR 上下文 |
|---|---|---|---|
| 锁 | 锁 | `device 锁 → controller 锁`，正常 | ❌ 死锁 |
| 无锁 | 锁 | 设备 fops 无锁执行；转发时 controller 正常加锁，**多设备共享总线仍被串行化**（推荐给仅任务访问的设备） | ❌ 转发卡在 controller 锁上死锁 |
| 无锁 | 无锁 | 完全由 fops 自行保证 | ✅ **唯一可用于 ISR 的组合** |
| 锁 | 无锁 | ⚠️ 两设备各持自己的锁、controller 不串行，**共享总线失去保护** | ❌ 死锁 |

要点：

- **需要串行化的是被共享的那一层**（controller/总线），它应保持加锁，
  这样多个设备访问同一总线仍被框架串行化。
- 被屏蔽锁的设备节点自身不再被串行化：其 fops 若分多次转发（写寄存器 +
  读数据），两次转发之间可能被其他调用者插入——框架只保证单次调用持锁。
- **只要链路上有一环从 ISR 进入，整条链都必须 `lock_disabled`**，
  否则会卡在上层锁上死锁；此时总线串行化责任转给驱动（无锁环形缓冲 /
  驱动内 irq mask）。
- `lock_disabled` 只作用于该节点本身，不影响父/子节点的锁配置。

### fops 的 ISR 安全责任

框架不再为 `lock_disabled` 节点提供任何串行化，该节点的 fops 必须自己保证
中断安全：只做寄存器访问，或与任务共享数据时使用无锁环形缓冲 / 在驱动内部
做 irq mask。框架无法检测 ISR，因此 `open/close/init/deinit` 在中断里调用
只能靠约定避免，不做运行时拒绝。

## 初始化顺序建议

1. 在调度器启动前或安全启动任务中调用 `elib_drv_init_tree()`。
2. 初始化完成后，各任务再用 `elib_drv_node_find()` 取句柄（或解析成设备 id 后
   用 `elib_drv_node_by_id()` 取回）并做 I/O；解析只做一次并缓存，热路径不再查名。
3. 关闭业务后再 `elib_drv_deinit()`；确保所有节点 `open_count == 0`。
