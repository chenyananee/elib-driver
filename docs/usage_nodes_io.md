**简体中文** | [English](usage_nodes_io.en.md)

# 统一节点 I/O

[返回 README](../README.md)

## 统一 fops

controller 和 device 使用同一张表：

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

所有钩子都可为 NULL。驱动私有数据放在节点 `ctx`，用
`elib_drv_node_ctx(node)` 取回。

## 自动 init

`elib_drv_init_tree()` 会自动对每个节点调用一次 `fops->init`（如果存在），
规则：

- controller 先于依赖它的节点；共享 controller 只初始化一次。
- 一次 init 中同一节点只调用一次。
- `deinit` 后再次 `init_tree` 会再次调用 init，所以 fops 必须幂等。
- 失败返回原错误，已成功节点按逆序 deinit。

## open / close

- `open/close` 是**可选**的，只用于调用 fops->open/close、引用计数和
  `ELIB_DRV_DEV_F_EXCLUSIVE`。
- 第一次 open 调用 fops->open；最后一次 close 调用 fops->close。
- 未 open 时 read/write/ioctl 仍然可用，适合“init 已经完成硬件初始化”的驱动。
- 独占节点在已打开时再次 open 返回 `-BUSY`。

## 访问权限位

`options.flags` 在 `EXCLUSIVE` 之外还提供三个**访问位**，与 `EXCLUSIVE` 正交：

| 位 | 允许的操作 |
|----|-----------|
| `ELIB_DRV_DEV_F_READABLE` | `elib_drv_read()` |
| `ELIB_DRV_DEV_F_WRITABLE` | `elib_drv_write()` |
| `ELIB_DRV_DEV_F_IOCTL` | `elib_drv_ioctl()`（控制/执行） |

规则：

- **未声明任何访问位 = 不受限**（`flags = 0` 或只有 `EXCLUSIVE` 的旧树行为不变）。
- 一旦声明任意访问位，即进入**白名单**：只有置位的操作被允许。
- 无权限的调用在**取节点锁之前**返回 `-ELIB_DRV_ERR_ACCESS`，不调用 fops、不产生
  日志，因此不会阻塞，可在 ISR 中安全返回。
- 优先级：参数非法 `-INVALID_PARAM` > 权限 `-ACCESS` > 钩子缺失 `-NOT_SUPPORTED`。
- `open/close` 只做所有权/引用计数，**不受访问位限制**。
- **ioctl 为什么单独一位**：ioctl 是控制面（复位、擦除、改波特率/总线配置、电源），
  能力大于普通读写；如果不单独设位，"只读"节点仍能被一条 ioctl 修改。
- init 会拒绝 `ELIB_DRV_DEV_F_MASK` 之外的位（`-INVALID_PARAM`），防止笔误退化成
  "未声明权限 = 不受限"。

示例：

```c
static const elib_drv_dt_node_t sensor = {
    .name = "sensor",
    .options = {
        .fops  = &sensor_fops,
        .ctx   = &sensor_cfg,
        .flags = ELIB_DRV_DEV_F_READABLE,   /* 只读 */
    },
};

/* read() 正常，write()/ioctl() 返回 -ELIB_DRV_ERR_ACCESS */
```

## read / write / ioctl

```c
int elib_drv_read(elib_drv_node_t *node, uint32_t ext,
                  void *buf, size_t len);
int elib_drv_write(elib_drv_node_t *node, uint32_t ext,
                   const void *buf, size_t len);
int elib_drv_ioctl(elib_drv_node_t *node, uint32_t cmd, void *arg);
```

- 任意节点都可调用；框架按 `node->dt->fops` 分发。
- read/write 在节点锁内调用 fops；返回值大于 len 映射为
  `-ELIB_DRV_ERR_IO`。
- fops 缺失返回 `-ELIB_DRV_ERR_NOT_SUPPORTED`。
- read/write 的 `buf == NULL && len != 0` 返回 `-INVALID_PARAM`。
- 节点 `lock_disabled = 1` 时**完全不加锁**，因此不阻塞也不打日志，
  可从中断调用；锁与并发规则见
  [usage_porting](usage_porting.md#中断isr)。

## ext 目标选择符

`ext` 是**总线无关**的目标选择符，框架原样透传给 fops：

| 总线 | `ext` 含义 | 示例 |
|------|-----------|------|
| i2c | 设备地址（7/8 位） | `elib_drv_read(i2c, 0x50, buf, len)` |
| spi | CS 序号 | `elib_drv_write(spi, 1u, buf, len)` |
| RS-485 | 从站地址 | `elib_drv_read(bus, 3u, buf, len)` |
| UART / 裸 ADC / GPIO | 无目标 | `ELIB_DRV_EXT_DEFAULT` |

- `#define ELIB_DRV_EXT_DEFAULT 0u`，约定为"不选目标/使用驱动默认目标"。
- 框架**不校验、不转换、不记日志**（read/write 本就不打印），合法性由驱动判断。
- 框架**不保留跨调用的目标状态**：每次调用都自带 `ext`，因此"选目标 + 传输"
  天然在一次持锁内完成，不会被其它调用者（含应用层直连 controller）插队。
- 驱动若完全不用 `ext`，形参上 `(void)ext;` 即可。

## device 转发到 controller

device 驱动按配置的 controller 名找到 controller，再调用同一套 I/O：

```c
static int sensor_read(elib_drv_node_t *node, uint32_t ext, void *buf,
                       size_t len)
{
    sensor_cfg_t *cfg = (sensor_cfg_t *)elib_drv_node_ctx(node);
    elib_drv_node_t *ctrl =
        elib_drv_node_find(elib_drv_node_controller_name(node));

    (void)ext;                  /* 目标由本设备硬件配置决定 */
    if (ctrl == NULL) {
        return -ELIB_DRV_ERR_NOT_FOUND;
    }
    /* 把自己的地址作为 ext 传给 controller */
    return elib_drv_read(ctrl, cfg->addr, buf, len);
}
```

- 框架在 device fops 内调用 `elib_drv_read(ctrl, ...)` 时会加 controller
  节点锁。
- 顺序是 `device 锁 → controller 锁`，禁止反向。
- device 不应直接调用 SPI/I2C 底层函数；controller 类型细节由 controller
  fops 负责。
- 目标随 `ext` 一起传递，controller 驱动无需在 ctx 里保存"当前设备"，
  多设备并发访问同一 controller 不会互相改错目标。

## controller 直连

UART、裸 ADC、GPIO 等直接操作 controller 节点：

```c
elib_drv_node_t *uart = elib_drv_node_find("uart0");

(void)elib_drv_open(uart, 0u);
(void)elib_drv_write(uart, ELIB_DRV_EXT_DEFAULT, "AT\r\n", 4u);
(void)elib_drv_close(uart);
```

UART 无目标选择，传 `ELIB_DRV_EXT_DEFAULT`。应用层也可以直接访问挂了设备的
controller（例如 `elib_drv_read(i2c, 0x68, buf, len)`），与 device 转发共用
同一把 controller 锁，且各自的 `ext` 互不干扰。

与 device 转发共用同一套 API 和同一把 controller 锁。

## 句柄与设备 id

初始化完成后，同一个节点有两种等价访问方式：

| 方式 | 解析 API | 热路径取用 | 适用 |
|------|----------|-----------|------|
| 缓存句柄 | `elib_drv_node_find(name)` | 直接用返回的 `elib_drv_node_t *` | 应用/驱动内长期持有 |
| 缓存设备 id | `elib_drv_node_id(name, &id)` | `elib_drv_node_by_id(id)` | id 放配置表/结构体；ISR 只读友好 |

- 设备 id 就是 `init_tree` 填充的句柄数组下标（0 … `node_count-1`），DFS 先序、
  **只数启用节点**。`deinit` 后失效；同一棵树重新 init 后重算一致，但**不要**
  把它当编译期常量——失能节点变化会让后面的 id 移位。
- 两条路径指向**同一个句柄对象**：`elib_drv_node_by_id(id)` 与
  `elib_drv_node_find(name)` 的返回值相等。
- `elib_drv_node_id()` 是**线性查找**（和 `node_find` 同一循环），只有
  `by_id()` 是 O(1)。
- 统一无效值：指针用 `NULL`、计数用 `0`、设备 id 用 `ELIB_DRV_NODE_ID_INVALID`
  （`UINT32_MAX`，家族 `-1` 的无符号形式）。`elib_drv_node_id()` 的任何失败
  都会把 out 写成该值；`elib_drv_node_by_id(ELIB_DRV_NODE_ID_INVALID)` 返回
  `NULL`。

### 热路径：懒加载缓存

**原则**：名字解析只做一次——启动期预解析（eager）或首次使用时解析（lazy）
都行，每笔 I/O 只用缓存。

句柄缓存：

```c
static elib_drv_node_t *s_i2c;      /* NULL = 尚未解析 */

static elib_drv_node_t *i2c_get(void)
{
    if (s_i2c == NULL) {            /* 懒加载：第一次调用才查名 */
        s_i2c = elib_drv_node_find("i2c1");
    }
    return s_i2c;                   /* 之后每次都是指针解引用 */
}
```

设备 id 缓存（无效值天然就是"尚未解析"标记）：

```c
static uint32_t s_i2c_id = ELIB_DRV_NODE_ID_INVALID;

static elib_drv_node_t *i2c_get(void)
{
    if (s_i2c_id == ELIB_DRV_NODE_ID_INVALID &&
        elib_drv_node_id("i2c1", &s_i2c_id) != 0) {
        return NULL;                /* 失败时 s_i2c_id 仍为无效值 */
    }
    return elib_drv_node_by_id(s_i2c_id);
}
```

- **失效**：`elib_drv_deinit()` 后句柄和 id 全部失效，应用侧必须清缓存——
  推荐一个 `drv_cache_reset()` 在 deinit 路径统一把句柄置 `NULL`、id 置
  `ELIB_DRV_NODE_ID_INVALID`。re-init 且树/`status` 变化时旧 id 可能指向别的
  节点，**绝不复用**。
- **并发/ISR**：查找 API 本身只读，可在任务间并发调用；但"首次写入缓存变量"
  不是线程安全的。懒加载要么在调度器启动前完成首次填充，要么用应用互斥量保护；
  **不要在 ISR 里做首次懒加载**——ISR 只读已经填好的缓存。
- **转发路径**：device 驱动优先用 init 时已解析好的
  `elib_drv_node_controller(node)`，而不是每笔 I/O 调
  `elib_drv_node_find(elib_drv_node_controller_name(node))`。

## 显式加锁

需要把多次 controller 操作合并时，驱动可显式加锁：

```c
if (elib_drv_node_lock(ctrl, 100u) != 0) {
    return -ELIB_DRV_ERR_LOCK;
}
/* 直接调用底层/controller 操作，不能再调 elib_drv_read(ctrl) 等会重复加锁的 API */
(void)elib_drv_node_unlock(ctrl);
```

注意：`elib_drv_read/write/ioctl` 自身会加节点锁，不能在已持有同一节点锁时
调用，否则可能自锁。对 `lock_disabled = 1` 的节点，`node_lock()/unlock()`
是空操作、直接返回 0，因此不会自锁也不会阻塞。

## 错误与返回值

| 情况 | 返回 |
|------|------|
| manager 未初始化 | `-NOT_INITIALIZED` |
| node/fops 参数非法 | `-INVALID_PARAM` |
| fops 钩子缺失 | `-NOT_SUPPORTED` |
| 锁超时/失败 | `-LOCK` |
| close 未打开节点 | `-NOT_OPEN` |
| read/write 驱动返回值 > len | `-IO` |
| 节点名/controller 查找失败 | `-NOT_FOUND` / 初始化为 `-INVALID_PARAM` |
| 访问位不允许该操作 | `-ACCESS`（取锁前返回，不调 fops） |
| 设备 id 解析失败 | `-NOT_FOUND` / `-INVALID_PARAM`，`out_id` 写成 `ELIB_DRV_NODE_ID_INVALID` |
| `ext` 取值非法 | 框架不校验，由驱动自行判定并返回其错误 |
