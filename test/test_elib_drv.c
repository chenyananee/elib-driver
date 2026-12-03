/* Functional regression tests for the unified device-tree driver framework. */
#include "elib_drv.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int g_failures;
static int g_checks;

#define CHECK(cond)                                                        \
    do {                                                                   \
        ++g_checks;                                                        \
        if (!(cond)) {                                                     \
            ++g_failures;                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                  \
    } while (0)

#define CHECK_EQ(actual, expected)                                         \
    do {                                                                   \
        int a_ = (int)(actual);                                            \
        int e_ = (int)(expected);                                          \
        ++g_checks;                                                        \
        if (a_ != e_) {                                                    \
            ++g_failures;                                                  \
            printf("FAIL %s:%d: %s == %d, expected %d\n",                  \
                   __FILE__, __LINE__, #actual, a_, e_);                   \
        }                                                                  \
    } while (0)

#define RUN_TEST(fn)                                                       \
    do {                                                                   \
        (void)elib_drv_deinit();                                           \
        printf("-- %s\n", #fn);                                            \
        fn();                                                              \
    } while (0)

/* ---- fake driver ------------------------------------------------------- */

typedef struct {
    int init_calls;
    int deinit_calls;
    int open_calls;
    int close_calls;
    int read_calls;
    int write_calls;
    int ioctl_calls;
    int init_rc;
    int open_rc;
    int read_rc;
    int write_rc;
    int ioctl_rc;
    int init_order;
    int deinit_order;
    uint32_t last_flags;
    uint32_t last_cmd;
    uint32_t last_ext;
    void *last_arg;
    size_t last_len;
    uint8_t last_write[32];
} fake_ctx_t;

static int g_init_seq;
static int g_deinit_seq;

static fake_ctx_t g_c0, g_d0, g_c1, g_d1, g_fdev;

static void ctx_reset(fake_ctx_t *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
}

static void reset_all(void)
{
    ctx_reset(&g_c0);
    ctx_reset(&g_d0);
    ctx_reset(&g_c1);
    ctx_reset(&g_d1);
    ctx_reset(&g_fdev);
    g_init_seq = 0;
    g_deinit_seq = 0;
}

static int fake_init(elib_drv_node_t *node)
{
    fake_ctx_t *ctx = (fake_ctx_t *)elib_drv_node_ctx(node);

    ++ctx->init_calls;
    ctx->init_order = ++g_init_seq;
    return ctx->init_rc;
}

static int fake_deinit(elib_drv_node_t *node)
{
    fake_ctx_t *ctx = (fake_ctx_t *)elib_drv_node_ctx(node);

    ++ctx->deinit_calls;
    ctx->deinit_order = ++g_deinit_seq;
    return 0;
}

static int fake_open(elib_drv_node_t *node, uint32_t flags)
{
    fake_ctx_t *ctx = (fake_ctx_t *)elib_drv_node_ctx(node);

    ++ctx->open_calls;
    ctx->last_flags = flags;
    return ctx->open_rc;
}

static int fake_close(elib_drv_node_t *node)
{
    fake_ctx_t *ctx = (fake_ctx_t *)elib_drv_node_ctx(node);

    ++ctx->close_calls;
    return 0;
}

static int fake_read(elib_drv_node_t *node, uint32_t ext, void *buf,
                     size_t len)
{
    fake_ctx_t *ctx = (fake_ctx_t *)elib_drv_node_ctx(node);

    ++ctx->read_calls;
    ctx->last_len = len;
    ctx->last_ext = ext;
    if (ctx->read_rc != 0) {
        return ctx->read_rc;
    }
    if (buf != NULL && len != 0u) {
        memset(buf, 0x5A, len);
    }
    return (int)len;
}

static int fake_write(elib_drv_node_t *node, uint32_t ext, const void *buf,
                      size_t len)
{
    fake_ctx_t *ctx = (fake_ctx_t *)elib_drv_node_ctx(node);

    ++ctx->write_calls;
    ctx->last_len = len;
    ctx->last_ext = ext;
    if (ctx->write_rc != 0) {
        return ctx->write_rc;
    }
    if (buf != NULL && len != 0u) {
        size_t copy = len < sizeof(ctx->last_write) ? len
                                                    : sizeof(ctx->last_write);
        memcpy(ctx->last_write, buf, copy);
    }
    return (int)len;
}

static int fake_ioctl(elib_drv_node_t *node, uint32_t cmd, void *arg)
{
    fake_ctx_t *ctx = (fake_ctx_t *)elib_drv_node_ctx(node);

    ++ctx->ioctl_calls;
    ctx->last_cmd = cmd;
    ctx->last_arg = arg;
    return ctx->ioctl_rc;
}

static int forward_read(elib_drv_node_t *node, uint32_t ext, void *buf,
                        size_t len)
{
    elib_drv_node_t *ctrl =
        elib_drv_node_find(elib_drv_node_controller_name(node));

    if (ctrl == NULL) {
        return -ELIB_DRV_ERR_NOT_FOUND;
    }
    return elib_drv_read(ctrl, ext, buf, len);
}

static int forward_write(elib_drv_node_t *node, uint32_t ext, const void *buf,
                         size_t len)
{
    elib_drv_node_t *ctrl =
        elib_drv_node_find(elib_drv_node_controller_name(node));

    if (ctrl == NULL) {
        return -ELIB_DRV_ERR_NOT_FOUND;
    }
    return elib_drv_write(ctrl, ext, buf, len);
}

static const elib_drv_fops_t g_full_fops = {
    fake_init, fake_deinit, fake_open, fake_close,
    fake_read, fake_write, fake_ioctl
};

/* A device whose target address comes from its own hardware config: it
 * ignores the caller's ext and forwards cfg->addr to the controller. */
typedef struct { uint32_t addr; } addr_cfg_t;

static int addr_forward_read(elib_drv_node_t *node, uint32_t ext, void *buf,
                             size_t len)
{
    addr_cfg_t *cfg = (addr_cfg_t *)elib_drv_node_ctx(node);
    elib_drv_node_t *ctrl =
        elib_drv_node_find(elib_drv_node_controller_name(node));

    (void)ext;
    if (ctrl == NULL) {
        return -ELIB_DRV_ERR_NOT_FOUND;
    }
    return elib_drv_read(ctrl, cfg->addr, buf, len);
}

static const elib_drv_fops_t g_forward_addr_fops = {
    NULL, NULL, NULL, NULL, addr_forward_read, NULL, NULL
};

static const elib_drv_fops_t g_forward_fops = {
    NULL, NULL, NULL, NULL, forward_read, forward_write, NULL
};
static const elib_drv_fops_t g_empty_fops = {
    NULL, NULL, NULL, NULL, NULL, NULL, NULL
};

/* ---- basic tree: c0 -> d0, c1 -> d1 -------------------------------- */

static const elib_drv_dt_node_t g_c0_children[] = {
    {
        .name = "d0",
        .options = {
            .fops = &g_full_fops,
            .ctx = &g_d0,
        },
    }
};
static const elib_drv_dt_node_t g_c1_children[] = {
    {
        .name = "d1",
        .options = {
            .fops = &g_full_fops,
            .ctx = &g_d1,
        },
    }
};
static const elib_drv_dt_node_t g_basic_roots[] = {
    {
        .name = "c0",
        .children = g_c0_children,
        .child_count = ELIB_DRV_ARRAY_SIZE(g_c0_children),
        .options = {
            .fops = &g_full_fops,
            .ctx = &g_c0,
        },
    },
    {
        .name = "c1",
        .children = g_c1_children,
        .child_count = ELIB_DRV_ARRAY_SIZE(g_c1_children),
        .options = {
            .fops = &g_full_fops,
            .ctx = &g_c1,
        },
    }
};
static const elib_drv_dt_t g_basic_tree = {
    g_basic_roots, ELIB_DRV_ARRAY_SIZE(g_basic_roots)
};

static elib_drv_node_t g_nodes[8];

/* ---- fake port --------------------------------------------------------- */

typedef struct {
    int dummy;
} fake_mutex_t;

static fake_mutex_t g_mutex_obj;
static int g_mutex_create_calls;
static int g_mutex_create_fail;
static int g_mutex_destroy_calls;
static int g_mutex_lock_calls;
static int g_mutex_unlock_calls;
static int g_mutex_lock_fail;
static uint32_t g_mutex_last_timeout;

static void *fake_mutex_create(const char *name)
{
    (void)name;
    ++g_mutex_create_calls;
    return g_mutex_create_fail ? NULL : (void *)&g_mutex_obj;
}

static void fake_mutex_destroy(void *mutex)
{
    (void)mutex;
    ++g_mutex_destroy_calls;
}

static int fake_mutex_lock(void *mutex, uint32_t timeout_ms)
{
    (void)mutex;
    g_mutex_last_timeout = timeout_ms;   /* recorded to prove pass-through */
    ++g_mutex_lock_calls;
    return g_mutex_lock_fail ? -1 : 0;
}

static int fake_mutex_unlock(void *mutex)
{
    (void)mutex;
    ++g_mutex_unlock_calls;
    return 0;
}

static const elib_drv_port_t g_fake_port = {
    fake_mutex_create, fake_mutex_destroy, fake_mutex_lock,
    fake_mutex_unlock
};

static void reset_port(void)
{
    g_mutex_create_calls = 0;
    g_mutex_create_fail = 0;
    g_mutex_destroy_calls = 0;
    g_mutex_lock_calls = 0;
    g_mutex_unlock_calls = 0;
    g_mutex_lock_fail = 0;
    g_mutex_last_timeout = 0xFFFFFFFFu;
}

/* ---- log capture ------------------------------------------------------- */

static char g_log[4096];
static size_t g_log_len;

static void log_clear(void)
{
    g_log[0] = '\0';
    g_log_len = 0u;
}

static int log_capture(const char *fmt, ...)
{
    va_list ap;
    int n;
    size_t room;

    if (g_log_len >= sizeof(g_log) - 1u) {
        return 0;
    }
    room = sizeof(g_log) - 1u - g_log_len;
    va_start(ap, fmt);
    n = vsnprintf(&g_log[g_log_len], room, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t add = (size_t)n < room ? (size_t)n : room;
        g_log_len += add;
    }
    return n;
}

/* ---- foreach callbacks ------------------------------------------------- */

static int foreach_count_cb(elib_drv_node_t *node, void *arg)
{
    (void)node;
    ++*(int *)arg;
    return 0;
}

static int foreach_stop_cb(elib_drv_node_t *node, void *arg)
{
    (void)node;
    ++*(int *)arg;
    return (*(int *)arg >= 2) ? 11 : 0;
}

/* ---- tests ------------------------------------------------------------- */

static void test_dt_node_count(void)
{
    const elib_drv_dt_t empty = { NULL, 0u };
    uint32_t count = 99u;
    elib_drv_dt_node_t depth_nodes[9];
    elib_drv_dt_t deep_tree;
    uint32_t i;

    CHECK_EQ(elib_drv_dt_node_count(&empty, &count), 0);
    CHECK_EQ(count, 0);
    CHECK_EQ(elib_drv_dt_node_count(&g_basic_tree, &count), 0);
    CHECK_EQ(count, 4);

    CHECK_EQ(elib_drv_dt_node_count(NULL, &count),
             -ELIB_DRV_ERR_INVALID_PARAM);
    CHECK_EQ(elib_drv_dt_node_count(&empty, NULL),
             -ELIB_DRV_ERR_INVALID_PARAM);

    {
        const elib_drv_dt_node_t bad[] = {
    {
        .name = "bad",
        .child_count = 1u,
    }
};
        const elib_drv_dt_t bad_tree = { bad, 1u };

        CHECK_EQ(elib_drv_dt_node_count(&bad_tree, &count),
                 -ELIB_DRV_ERR_INVALID_PARAM);
    }

    memset(depth_nodes, 0, sizeof(depth_nodes));
    for (i = 0u; i < 9u; ++i) {
        depth_nodes[i].name = "nested";
        if (i + 1u < 9u) {
            depth_nodes[i].children = &depth_nodes[i + 1u];
            depth_nodes[i].child_count = 1u;
        }
    }
    deep_tree.children = &depth_nodes[0];
    deep_tree.child_count = 1u;
    CHECK_EQ(elib_drv_dt_node_count(&deep_tree, &count),
             -ELIB_DRV_ERR_INVALID_PARAM);
}

static void test_init_basic(void)
{
    reset_all();
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);
    CHECK(elib_drv_node_find("c0") != NULL);
    CHECK(elib_drv_node_find("d1") != NULL);
    CHECK(elib_drv_node_find("missing") == NULL);
    CHECK(elib_drv_of_find("c0") != NULL);
    CHECK(elib_drv_of_find("missing") == NULL);

    CHECK_EQ(g_c0.init_calls, 1);
    CHECK_EQ(g_d0.init_calls, 1);
    CHECK_EQ(g_c1.init_calls, 1);
    CHECK_EQ(g_d1.init_calls, 1);
    CHECK(g_c0.init_order < g_d0.init_order);
    CHECK(g_c1.init_order < g_d1.init_order);

    {
        elib_drv_node_t *c0 = elib_drv_node_find("c0");
        elib_drv_node_t *d0 = elib_drv_node_find("d0");
        const elib_drv_dt_node_t *dt = elib_drv_of_find("d0");
        uint32_t children = 0u;

        CHECK(c0 != NULL && d0 != NULL && dt != NULL);
        CHECK_EQ(strcmp(elib_drv_node_name(c0), "c0"), 0);
        CHECK_EQ(strcmp(elib_drv_node_name(d0), "d0"), 0);
        CHECK(elib_drv_node_ctx(d0) == (void *)&g_d0);
        CHECK(elib_drv_node_controller(d0) == c0);
        CHECK_EQ(strcmp(elib_drv_node_controller_name(d0), "c0"), 0);
        CHECK(elib_drv_node_controller(c0) == NULL);
        CHECK(elib_drv_node_controller_name(c0) == NULL);
        CHECK_EQ(elib_drv_node_child_count(c0), 1);
        CHECK_EQ(elib_drv_node_open_count(d0), 0);
        CHECK(elib_drv_of_config(dt) == (const void *)&g_d0);
        CHECK_EQ(strcmp(elib_drv_of_name(dt), "d0"), 0);
        CHECK(elib_drv_of_controller(dt) == NULL);
        CHECK(elib_drv_of_children(c0->dt, &children) == g_c0_children);
        CHECK_EQ(children, 1);
    }

    {
        int n = 0;
        CHECK_EQ(elib_drv_node_foreach(foreach_count_cb, &n), 0);
        CHECK_EQ(n, 4);
        CHECK_EQ(elib_drv_node_foreach(NULL, NULL),
                 -ELIB_DRV_ERR_INVALID_PARAM);
    }

    CHECK_EQ(elib_drv_deinit(), 0);
    CHECK(elib_drv_node_find("c0") == NULL);
    CHECK_EQ(elib_drv_deinit(), -ELIB_DRV_ERR_NOT_INITIALIZED);

    CHECK(g_d0.deinit_order < g_c0.deinit_order);
    CHECK(g_d1.deinit_order < g_c1.deinit_order);
    CHECK_EQ(g_c0.deinit_calls, 1);
    CHECK_EQ(g_d0.deinit_calls, 1);
    CHECK(g_init_seq > 0);
    CHECK(g_deinit_seq > 0);
}

static void test_node_id_lookup(void)
{
    static const char *const names[] = { "c0", "d0", "c1", "d1" };
    uint32_t id;
    uint32_t i;

    reset_all();
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);

    /* ids follow the DFS pre-order of the enabled tree */
    for (i = 0u; i < ELIB_DRV_ARRAY_SIZE(names); ++i) {
        elib_drv_node_t *node;

        id = 99u;
        CHECK_EQ(elib_drv_node_id(names[i], &id), 0);
        CHECK_EQ(id, i);
        node = elib_drv_node_find(names[i]);
        CHECK(node != NULL);
        CHECK(elib_drv_node_by_id(id) == node);
        CHECK_EQ(strcmp(elib_drv_node_name(node), names[i]), 0);
    }

    /* both paths address one object: controller resolution and I/O agree */
    {
        uint32_t d_id;
        uint32_t c_id;
        elib_drv_node_t *dev;

        CHECK_EQ(elib_drv_node_id("d0", &d_id), 0);
        CHECK_EQ(elib_drv_node_id("c0", &c_id), 0);
        dev = elib_drv_node_by_id(d_id);
        CHECK(dev != NULL);
        CHECK(elib_drv_node_controller(dev) == elib_drv_node_by_id(c_id));

        CHECK_EQ(elib_drv_read(dev, 7u, NULL, 0u), 0);
        CHECK_EQ(g_d0.read_calls, 1);
        CHECK_EQ(g_d0.last_ext, 7u);
    }

    /* every failure leaves the one canonical invalid id */
    id = 77u;
    CHECK_EQ(elib_drv_node_id("missing", &id), -ELIB_DRV_ERR_NOT_FOUND);
    CHECK_EQ(id, ELIB_DRV_NODE_ID_INVALID);
    id = 77u;
    CHECK_EQ(elib_drv_node_id("", &id), -ELIB_DRV_ERR_NOT_FOUND);
    CHECK_EQ(id, ELIB_DRV_NODE_ID_INVALID);
    id = 77u;
    CHECK_EQ(elib_drv_node_id(NULL, &id), -ELIB_DRV_ERR_INVALID_PARAM);
    CHECK_EQ(id, ELIB_DRV_NODE_ID_INVALID);
    CHECK_EQ(elib_drv_node_id("c0", NULL), -ELIB_DRV_ERR_INVALID_PARAM);

    /* the sentinel itself is UINT32_MAX and is always rejected by by_id */
    {
        uint32_t sentinel = ELIB_DRV_NODE_ID_INVALID;

        CHECK(sentinel == UINT32_MAX);
    }
    CHECK(elib_drv_node_by_id(ELIB_DRV_NODE_ID_INVALID) == NULL);
    CHECK(elib_drv_node_by_id((uint32_t)ELIB_DRV_ARRAY_SIZE(names)) == NULL);

    /* disabled nodes get no id and do not consume one */
    {
        static const elib_drv_dt_node_t disabled_roots[] = {
            { .name = "a", .options = { .fops = &g_empty_fops } },
            {
                .name = "b",
                .status = ELIB_DRV_STATUS_DISABLED,
                .options = { .fops = &g_empty_fops },
            },
            { .name = "c", .options = { .fops = &g_empty_fops } },
        };
        static const elib_drv_dt_t disabled_tree = {
            disabled_roots, ELIB_DRV_ARRAY_SIZE(disabled_roots)
        };
        uint32_t a_id;
        uint32_t c_id;

        CHECK_EQ(elib_drv_deinit(), 0);
        CHECK_EQ(elib_drv_init_tree(NULL, &disabled_tree, g_nodes, 8u), 0);
        CHECK_EQ(elib_drv_node_id("a", &a_id), 0);
        CHECK_EQ(a_id, 0u);
        CHECK_EQ(elib_drv_node_id("c", &c_id), 0);
        CHECK_EQ(c_id, 1u);
        id = 33u;
        CHECK_EQ(elib_drv_node_id("b", &id), -ELIB_DRV_ERR_NOT_FOUND);
        CHECK_EQ(id, ELIB_DRV_NODE_ID_INVALID);
        CHECK(elib_drv_node_by_id(2u) == NULL);
        CHECK_EQ(elib_drv_deinit(), 0);
    }

    /* lifecycle: deinit invalidates ids, re-init reproduces them */
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);
    CHECK_EQ(elib_drv_deinit(), 0);
    CHECK(elib_drv_node_by_id(0u) == NULL);
    id = 55u;
    CHECK_EQ(elib_drv_node_id("c0", &id), -ELIB_DRV_ERR_NOT_INITIALIZED);
    CHECK_EQ(id, ELIB_DRV_NODE_ID_INVALID);
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);
    CHECK_EQ(elib_drv_node_id("c1", &id), 0);
    CHECK_EQ(id, 2u);
    CHECK_EQ(elib_drv_deinit(), 0);

    /* empty tree: initialized, but nothing to resolve */
    {
        static const elib_drv_dt_t empty_tree = { NULL, 0u };

        CHECK_EQ(elib_drv_init_tree(NULL, &empty_tree, NULL, 0u), 0);
        id = 44u;
        CHECK_EQ(elib_drv_node_id("x", &id), -ELIB_DRV_ERR_NOT_FOUND);
        CHECK_EQ(id, ELIB_DRV_NODE_ID_INVALID);
        CHECK(elib_drv_node_by_id(0u) == NULL);
        CHECK_EQ(elib_drv_deinit(), 0);
    }
}

/* ---- lazy-cache idioms recommended by the docs (usage_nodes_io) -------- */

static elib_drv_node_t *g_lazy_handle;
static uint32_t g_lazy_id = ELIB_DRV_NODE_ID_INVALID;

/* Handle cache: NULL means "not resolved yet". */
static elib_drv_node_t *lazy_handle_get(void)
{
    if (g_lazy_handle == NULL) {
        g_lazy_handle = elib_drv_node_find("d1");
    }
    return g_lazy_handle;
}

/* Id cache: the invalid sentinel doubles as "not resolved yet". */
static elib_drv_node_t *lazy_id_get(void)
{
    if (g_lazy_id == ELIB_DRV_NODE_ID_INVALID &&
        elib_drv_node_id("d1", &g_lazy_id) != 0) {
        return NULL;
    }
    return elib_drv_node_by_id(g_lazy_id);
}

/* deinit-path hook the docs require: drop every cached handle and id. */
static void lazy_cache_reset(void)
{
    g_lazy_handle = NULL;
    g_lazy_id = ELIB_DRV_NODE_ID_INVALID;
}

static void test_lazy_cache_pattern(void)
{
    elib_drv_node_t *by_handle;

    reset_all();
    lazy_cache_reset();
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);

    /* first use resolves the name; later calls reuse the cache */
    by_handle = lazy_handle_get();
    CHECK(by_handle != NULL);
    CHECK(g_lazy_handle == by_handle);
    CHECK(lazy_handle_get() == by_handle);

    CHECK(lazy_id_get() != NULL);
    CHECK_EQ(g_lazy_id, 3u);             /* d1 is the 4th enabled node */
    CHECK(lazy_id_get() == by_handle);   /* both caches agree */

    /* the cached handle is usable without another name lookup */
    CHECK_EQ(elib_drv_node_open_count(by_handle), 0u);

    /* deinit invalidates the manager: stale caches must be reset */
    CHECK_EQ(elib_drv_deinit(), 0);
    lazy_cache_reset();
    CHECK(lazy_handle_get() == NULL);
    CHECK(lazy_id_get() == NULL);

    /* after re-init the same names resolve again */
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);
    CHECK(lazy_handle_get() == elib_drv_node_find("d1"));
    CHECK(lazy_id_get() == elib_drv_node_by_id(3u));
    CHECK_EQ(elib_drv_deinit(), 0);
    lazy_cache_reset();
}

static void test_init_auto_all_and_reinit(void)
{
    reset_all();
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);
    CHECK_EQ(g_c0.init_calls, 1);
    CHECK_EQ(g_d0.init_calls, 1);
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)),
             -ELIB_DRV_ERR_ALREADY_INIT);
    CHECK_EQ(elib_drv_deinit(), 0);
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);
    CHECK_EQ(g_c0.init_calls, 2);
    CHECK_EQ(g_d0.init_calls, 2);
    CHECK_EQ(elib_drv_deinit(), 0);
}

static void test_controller_chain_and_cycle(void)
{
    static fake_ctx_t ca, cb, cc;
    static const elib_drv_dt_node_t chain_nodes[] = {
    {
        .name = "a",
        .options = {
            .fops = &g_full_fops,
            .ctx = &ca,
        },
    },
    {
        .name = "b",
        .options = {
            .fops = &g_full_fops,
            .ctx = &cb,
            .controller = "a",
        },
    },
    {
        .name = "c",
        .options = {
            .fops = &g_full_fops,
            .ctx = &cc,
            .controller = "b",
        },
    }
};
    static const elib_drv_dt_t chain_tree = {
        chain_nodes, ELIB_DRV_ARRAY_SIZE(chain_nodes)
    };
    static fake_ctx_t xa, xb;
    static const elib_drv_dt_node_t cycle_nodes[] = {
    {
        .name = "xa",
        .options = {
            .fops = &g_full_fops,
            .ctx = &xa,
            .controller = "xb",
        },
    },
    {
        .name = "xb",
        .options = {
            .fops = &g_full_fops,
            .ctx = &xb,
            .controller = "xa",
        },
    }
};
    static const elib_drv_dt_t cycle_tree = {
        cycle_nodes, ELIB_DRV_ARRAY_SIZE(cycle_nodes)
    };

    ctx_reset(&ca);
    ctx_reset(&cb);
    ctx_reset(&cc);
    CHECK_EQ(elib_drv_init_tree(NULL, &chain_tree, g_nodes, 8u), 0);
    CHECK_EQ(ca.init_calls, 1);
    CHECK_EQ(cb.init_calls, 1);
    CHECK_EQ(cc.init_calls, 1);
    CHECK(ca.init_order < cb.init_order);
    CHECK(cb.init_order < cc.init_order);
    CHECK(elib_drv_node_controller(elib_drv_node_find("b")) ==
          elib_drv_node_find("a"));
    CHECK(elib_drv_node_controller(elib_drv_node_find("c")) ==
          elib_drv_node_find("b"));
    CHECK_EQ(elib_drv_deinit(), 0);
    CHECK(cc.deinit_order < cb.deinit_order);
    CHECK(cb.deinit_order < ca.deinit_order);

    ctx_reset(&xa);
    ctx_reset(&xb);
    CHECK_EQ(elib_drv_init_tree(NULL, &cycle_tree, g_nodes, 8u),
             -ELIB_DRV_ERR_INVALID_PARAM);
    CHECK_EQ(xa.init_calls, 0);
    CHECK_EQ(xb.init_calls, 0);
    CHECK_EQ(elib_drv_deinit(), -ELIB_DRV_ERR_NOT_INITIALIZED);
}

static void test_init_failure_rollback(void)
{
    reset_all();
    g_d0.init_rc = -ELIB_DRV_ERR_IO;
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)),
             -ELIB_DRV_ERR_IO);
    CHECK_EQ(g_c0.init_calls, 1);
    CHECK_EQ(g_d0.init_calls, 1);
    CHECK_EQ(g_d0.deinit_calls, 0);
    CHECK_EQ(g_c0.deinit_calls, 1);
    CHECK(elib_drv_node_find("c0") == NULL);
    CHECK_EQ(elib_drv_deinit(), -ELIB_DRV_ERR_NOT_INITIALIZED);

    reset_all();
    g_c0.init_rc = -ELIB_DRV_ERR_IO;
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)),
             -ELIB_DRV_ERR_IO);
    CHECK_EQ(g_c0.init_calls, 1);
    CHECK_EQ(g_d0.init_calls, 0);
    CHECK_EQ(g_c0.deinit_calls, 0);
    CHECK_EQ(elib_drv_deinit(), -ELIB_DRV_ERR_NOT_INITIALIZED);

    reset_all();
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);
    CHECK_EQ(elib_drv_deinit(), 0);
}

static void test_tree_validation(void)
{
    const elib_drv_dt_t empty = { NULL, 0u };
    elib_drv_dt_node_t bad_nodes[2];
    elib_drv_dt_t bad_tree;

    reset_all();
    CHECK_EQ(elib_drv_init_tree(NULL, &empty, NULL, 0u), 0);
    CHECK_EQ(elib_drv_deinit(), 0);

    reset_all();
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes, 3u),
             -ELIB_DRV_ERR_NO_SLOT);
    CHECK_EQ(elib_drv_deinit(), -ELIB_DRV_ERR_NOT_INITIALIZED);

    CHECK_EQ(elib_drv_init_tree(NULL, NULL, g_nodes, 8u),
             -ELIB_DRV_ERR_INVALID_PARAM);

    memset(bad_nodes, 0, sizeof(bad_nodes));
    bad_nodes[0].name = "dup";
    bad_nodes[1].name = "dup";
    bad_tree.children = bad_nodes;
    bad_tree.child_count = 2u;
    CHECK_EQ(elib_drv_init_tree(NULL, &bad_tree, g_nodes, 8u),
             -ELIB_DRV_ERR_ALREADY_EXIST);

    bad_nodes[0].name = "";
    bad_nodes[1].name = "x";
    CHECK_EQ(elib_drv_init_tree(NULL, &bad_tree, g_nodes, 8u),
             -ELIB_DRV_ERR_INVALID_PARAM);

    bad_nodes[0].name = "a";
    bad_nodes[1].name = "b";
    bad_nodes[0].options.controller = "missing";
    CHECK_EQ(elib_drv_init_tree(NULL, &bad_tree, g_nodes, 8u),
             -ELIB_DRV_ERR_NOT_FOUND);

    bad_nodes[0].options.controller = "";
    CHECK_EQ(elib_drv_init_tree(NULL, &bad_tree, g_nodes, 8u),
             -ELIB_DRV_ERR_INVALID_PARAM);

    bad_nodes[0].options.controller = "a";
    CHECK_EQ(elib_drv_init_tree(NULL, &bad_tree, g_nodes, 8u),
             -ELIB_DRV_ERR_INVALID_PARAM);

    bad_nodes[0].options.controller = NULL;
    CHECK_EQ(elib_drv_init_tree(NULL, &bad_tree, g_nodes, 1u),
             -ELIB_DRV_ERR_NO_SLOT);

    {
        elib_drv_port_t bad_port;
        memset(&bad_port, 0, sizeof(bad_port));
        CHECK_EQ(elib_drv_init_tree(&bad_port, &g_basic_tree, g_nodes,
                                    ELIB_DRV_ARRAY_SIZE(g_nodes)),
                 -ELIB_DRV_ERR_INVALID_PARAM);
    }

    CHECK_EQ(elib_drv_deinit(), -ELIB_DRV_ERR_NOT_INITIALIZED);
}

static void test_io_without_open(void)
{
    elib_drv_node_t *d0;
    uint8_t buf[4];
    uint8_t out[4] = { 1u, 2u, 3u, 4u };
    int tag = 7;

    reset_all();
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes,
                                ELIB_DRV_ARRAY_SIZE(g_nodes)), 0);
    d0 = elib_drv_node_find("d0");
    CHECK(d0 != NULL);

    memset(buf, 0, sizeof(buf));
    CHECK_EQ(elib_drv_read(d0, 0u, buf, sizeof(buf)), (int)sizeof(buf));
    CHECK_EQ(g_d0.read_calls, 1);
    CHECK_EQ(g_d0.last_len, sizeof(buf));
    CHECK_EQ(buf[0], 0x5A);

    CHECK_EQ(elib_drv_write(d0, 0u, out, sizeof(out)), (int)sizeof(out));
    CHECK_EQ(g_d0.write_calls, 1);
    CHECK_EQ(g_d0.last_len, sizeof(out));
    CHECK(memcmp(g_d0.last_write, out, sizeof(out)) == 0);

    CHECK_EQ(elib_drv_ioctl(d0, ELIB_DRV_IOC(1u, 2u), &tag), 0);
    CHECK_EQ(g_d0.ioctl_calls, 1);
    CHECK_EQ(g_d0.last_cmd, ELIB_DRV_IOC(1u, 2u));
    CHECK(g_d0.last_arg == (void *)&tag);

    CHECK_EQ(elib_drv_close(d0), -ELIB_DRV_ERR_NOT_OPEN);
    CHECK_EQ(elib_drv_open(d0, 0x11u), 0);
    CHECK_EQ(g_d0.open_calls, 1);
    CHECK_EQ(g_d0.last_flags, 0x11u);
    CHECK_EQ(elib_drv_open(d0, 0), 0);
    CHECK_EQ(g_d0.open_calls, 1);
    CHECK_EQ(elib_drv_node_open_count(d0), 2);
    CHECK_EQ(elib_drv_close(d0), 0);
    CHECK_EQ(elib_drv_close(d0), 0);
    CHECK_EQ(g_d0.close_calls, 1);
    CHECK_EQ(elib_drv_node_open_count(d0), 0);

    g_d0.read_rc = 100;
    CHECK_EQ(elib_drv_read(d0, 0u, buf, 1u), -ELIB_DRV_ERR_IO);
    g_d0.read_rc = 0;

    CHECK_EQ(elib_drv_read(NULL, 0u, buf, sizeof(buf)),
             -ELIB_DRV_ERR_INVALID_PARAM);
    CHECK_EQ(elib_drv_read(d0, 0u, NULL, 1u),
             -ELIB_DRV_ERR_INVALID_PARAM);
    CHECK_EQ(elib_drv_write(d0, 0u, NULL, 1u),
             -ELIB_DRV_ERR_INVALID_PARAM);
    CHECK_EQ(elib_drv_read(d0, 0u, buf, (size_t)INT_MAX + 1u),
             -ELIB_DRV_ERR_INVALID_PARAM);

    CHECK_EQ(elib_drv_deinit(), 0);
}

static void test_exclusive_and_failure(void)
{
    static fake_ctx_t ex_ctx;
    static const elib_drv_dt_node_t ex_node[] = {
    {
        .name = "ex",
        .options = {
            .fops = &g_full_fops,
            .ctx = &ex_ctx,
            .flags = ELIB_DRV_DEV_F_EXCLUSIVE,
        },
    }
};
    static const elib_drv_dt_t ex_tree = { ex_node, 1u };
    elib_drv_node_t *ex;
    uint8_t buf[1];

    ctx_reset(&ex_ctx);
    CHECK_EQ(elib_drv_init_tree(NULL, &ex_tree, g_nodes, 8u), 0);
    ex = elib_drv_node_find("ex");
    CHECK(ex != NULL);
    CHECK_EQ(elib_drv_open(ex, 0), 0);
    CHECK_EQ(elib_drv_open(ex, 0), -ELIB_DRV_ERR_BUSY);
    CHECK_EQ(elib_drv_read(ex, 0u, buf, sizeof(buf)), (int)sizeof(buf));
    CHECK_EQ(elib_drv_close(ex), 0);
    CHECK_EQ(elib_drv_open(ex, 0), 0);

    ex_ctx.open_rc = -ELIB_DRV_ERR_IO;
    CHECK_EQ(elib_drv_close(ex), 0);
    CHECK_EQ(elib_drv_open(ex, 0), -ELIB_DRV_ERR_IO);
    CHECK_EQ(elib_drv_node_open_count(ex), 0);
    ex_ctx.open_rc = 0;
    CHECK_EQ(elib_drv_deinit(), 0);

    reset_all();
    g_d0.open_rc = -ELIB_DRV_ERR_IO;
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes, 8u), 0);
    {
        elib_drv_node_t *d0 = elib_drv_node_find("d0");
        CHECK_EQ(elib_drv_open(d0, 0), -ELIB_DRV_ERR_IO);
        CHECK_EQ(elib_drv_node_open_count(d0), 0);
        CHECK_EQ(elib_drv_close(d0), -ELIB_DRV_ERR_NOT_OPEN);
    }
    CHECK_EQ(elib_drv_deinit(), 0);
}

/* One node's expected access matrix, checked against the three I/O entries. */
static void check_access(const char *name, int can_read, int can_write,
                         int can_ioctl)
{
    elib_drv_node_t *node = elib_drv_node_find(name);
    uint8_t buf[2] = { 0u, 0u };
    int tag = 1;
    int rc;

    CHECK(node != NULL);
    if (node == NULL) {
        return;
    }

    rc = elib_drv_read(node, 0u, buf, sizeof(buf));
    CHECK_EQ(rc, can_read ? (int)sizeof(buf) : -ELIB_DRV_ERR_ACCESS);

    rc = elib_drv_write(node, 0u, buf, sizeof(buf));
    CHECK_EQ(rc, can_write ? (int)sizeof(buf) : -ELIB_DRV_ERR_ACCESS);

    rc = elib_drv_ioctl(node, ELIB_DRV_IOC(1u, 1u), &tag);
    CHECK_EQ(rc, can_ioctl ? 0 : -ELIB_DRV_ERR_ACCESS);
}

static void test_access_flags(void)
{
    static fake_ctx_t p_ctx[7];
    static const elib_drv_dt_node_t p_nodes[] = {
        {
            .name = "p_none",
            .options = { .fops = &g_full_fops, .ctx = &p_ctx[0] },
        },
        {
            .name = "p_ro",
            .options = {
                .fops = &g_full_fops,
                .ctx = &p_ctx[1],
                .flags = ELIB_DRV_DEV_F_READABLE,
            },
        },
        {
            .name = "p_wo",
            .options = {
                .fops = &g_full_fops,
                .ctx = &p_ctx[2],
                .flags = ELIB_DRV_DEV_F_WRITABLE,
            },
        },
        {
            .name = "p_rw",
            .options = {
                .fops = &g_full_fops,
                .ctx = &p_ctx[3],
                .flags = ELIB_DRV_DEV_F_READABLE | ELIB_DRV_DEV_F_WRITABLE,
            },
        },
        {
            .name = "p_io",
            .options = {
                .fops = &g_full_fops,
                .ctx = &p_ctx[4],
                .flags = ELIB_DRV_DEV_F_IOCTL,
            },
        },
        {
            .name = "p_rwio",
            .options = {
                .fops = &g_full_fops,
                .ctx = &p_ctx[5],
                .flags = ELIB_DRV_DEV_F_READABLE | ELIB_DRV_DEV_F_WRITABLE |
                         ELIB_DRV_DEV_F_IOCTL,
            },
        },
        {
            .name = "p_excl",
            .options = {
                .fops = &g_full_fops,
                .ctx = &p_ctx[6],
                .flags = ELIB_DRV_DEV_F_EXCLUSIVE,
            },
        },
    };
    static const elib_drv_dt_t p_tree = { p_nodes,
                                          ELIB_DRV_ARRAY_SIZE(p_nodes) };
    uint8_t buf[2] = { 0u, 0u };
    uint32_t locks;
    uint32_t i;
    elib_drv_node_t *node;

    reset_all();
    for (i = 0u; i < ELIB_DRV_ARRAY_SIZE(p_ctx); ++i) {
        ctx_reset(&p_ctx[i]);
    }
    CHECK_EQ(elib_drv_init_tree(NULL, &p_tree, g_nodes, 8u), 0);

    /* the full allow-list matrix */
    check_access("p_none", 1, 1, 1);    /* no access bit = unrestricted */
    check_access("p_excl", 1, 1, 1);    /* EXCLUSIVE is not an access bit */
    check_access("p_ro", 1, 0, 0);
    check_access("p_wo", 0, 1, 0);
    check_access("p_rw", 1, 1, 0);
    check_access("p_io", 0, 0, 1);
    check_access("p_rwio", 1, 1, 1);

    /* a denied operation never reaches the driver */
    CHECK_EQ(p_ctx[1].write_calls, 0);
    CHECK_EQ(p_ctx[1].ioctl_calls, 0);
    CHECK_EQ(p_ctx[2].read_calls, 0);
    CHECK_EQ(p_ctx[2].ioctl_calls, 0);
    CHECK_EQ(p_ctx[3].ioctl_calls, 0);
    CHECK_EQ(p_ctx[4].read_calls, 0);
    CHECK_EQ(p_ctx[4].write_calls, 0);

    CHECK_EQ(elib_drv_deinit(), 0);

    /* a denied call returns before the node lock is taken */
    reset_port();
    CHECK_EQ(elib_drv_init_tree(&g_fake_port, &p_tree, g_nodes, 8u), 0);
    CHECK_EQ(g_mutex_create_calls, (int)ELIB_DRV_ARRAY_SIZE(p_nodes));
    locks = (uint32_t)g_mutex_lock_calls;
    node = elib_drv_node_find("p_ro");
    CHECK(node != NULL);
    CHECK_EQ(elib_drv_write(node, 0u, buf, sizeof(buf)),
             -ELIB_DRV_ERR_ACCESS);
    CHECK_EQ((uint32_t)g_mutex_lock_calls, locks);

    /* open/close are ownership, not data access: never gated */
    CHECK_EQ(elib_drv_open(node, 0u), 0);
    CHECK_EQ(elib_drv_node_open_count(node), 1u);
    CHECK_EQ(elib_drv_close(node), 0);
    CHECK_EQ(elib_drv_deinit(), 0);

    /* ACCESS outranks NOT_SUPPORTED; a legacy node still gets NOT_SUPPORTED */
    {
        static fake_ctx_t e_ctx[2];
        static const elib_drv_dt_node_t e_nodes[] = {
            {
                .name = "e_wo",
                .options = {
                    .fops = &g_empty_fops,
                    .ctx = &e_ctx[0],
                    .flags = ELIB_DRV_DEV_F_WRITABLE,
                },
            },
            {
                .name = "e_none",
                .options = { .fops = &g_empty_fops, .ctx = &e_ctx[1] },
            },
        };
        static const elib_drv_dt_t e_tree = { e_nodes,
                                              ELIB_DRV_ARRAY_SIZE(e_nodes) };
        elib_drv_node_t *e_wo;
        elib_drv_node_t *e_none;

        ctx_reset(&e_ctx[0]);
        ctx_reset(&e_ctx[1]);
        CHECK_EQ(elib_drv_init_tree(NULL, &e_tree, g_nodes, 8u), 0);
        e_wo = elib_drv_node_find("e_wo");
        e_none = elib_drv_node_find("e_none");
        CHECK(e_wo != NULL && e_none != NULL);
        CHECK_EQ(elib_drv_read(e_wo, 0u, buf, sizeof(buf)),
                 -ELIB_DRV_ERR_ACCESS);
        CHECK_EQ(elib_drv_read(e_none, 0u, buf, sizeof(buf)),
                 -ELIB_DRV_ERR_NOT_SUPPORTED);
        CHECK_EQ(elib_drv_deinit(), 0);
    }

    /* forwarding: the controller's own permissions apply */
    {
        static fake_ctx_t bus_ctx;
        static fake_ctx_t dev_ctx;
        static const elib_drv_dt_node_t ro_children[] = {
            {
                .name = "f_dev",
                .options = {
                    .fops = &g_forward_fops,
                    .ctx = &dev_ctx,
                    .flags = ELIB_DRV_DEV_F_WRITABLE,
                },
            },
        };
        static const elib_drv_dt_node_t ro_roots[] = {
            {
                .name = "f_bus",
                .children = ro_children,
                .child_count = ELIB_DRV_ARRAY_SIZE(ro_children),
                .options = {
                    .fops = &g_full_fops,
                    .ctx = &bus_ctx,
                    .flags = ELIB_DRV_DEV_F_READABLE,
                },
            },
        };
        static const elib_drv_dt_t ro_tree = { ro_roots,
                                               ELIB_DRV_ARRAY_SIZE(ro_roots) };

        ctx_reset(&bus_ctx);
        ctx_reset(&dev_ctx);
        CHECK_EQ(elib_drv_init_tree(NULL, &ro_tree, g_nodes, 8u), 0);
        node = elib_drv_node_find("f_dev");
        CHECK(node != NULL);
        CHECK_EQ(elib_drv_write(node, 0u, buf, sizeof(buf)),
                 -ELIB_DRV_ERR_ACCESS);
        CHECK_EQ(bus_ctx.write_calls, 0);
        CHECK_EQ(elib_drv_deinit(), 0);
    }

    /* a read/write controller lets the forwarded write through */
    {
        static fake_ctx_t bus_ctx;
        static fake_ctx_t dev_ctx;
        static const elib_drv_dt_node_t rw_children[] = {
            {
                .name = "f2_dev",
                .options = {
                    .fops = &g_forward_fops,
                    .ctx = &dev_ctx,
                    .flags = ELIB_DRV_DEV_F_WRITABLE,
                },
            },
        };
        static const elib_drv_dt_node_t rw_roots[] = {
            {
                .name = "f2_bus",
                .children = rw_children,
                .child_count = ELIB_DRV_ARRAY_SIZE(rw_children),
                .options = {
                    .fops = &g_full_fops,
                    .ctx = &bus_ctx,
                    .flags = ELIB_DRV_DEV_F_READABLE |
                             ELIB_DRV_DEV_F_WRITABLE,
                },
            },
        };
        static const elib_drv_dt_t rw_tree = { rw_roots,
                                               ELIB_DRV_ARRAY_SIZE(rw_roots) };

        ctx_reset(&bus_ctx);
        ctx_reset(&dev_ctx);
        CHECK_EQ(elib_drv_init_tree(NULL, &rw_tree, g_nodes, 8u), 0);
        node = elib_drv_node_find("f2_dev");
        CHECK(node != NULL);
        CHECK_EQ(elib_drv_write(node, 0u, buf, sizeof(buf)),
                 (int)sizeof(buf));
        CHECK_EQ(bus_ctx.write_calls, 1);
        CHECK_EQ(elib_drv_deinit(), 0);
    }

    /* undefined flag bits are rejected at init, before any callback runs */
    {
        static fake_ctx_t bad_ctx;
        static const elib_drv_dt_node_t bad_nodes[] = {
            {
                .name = "bad",
                .options = {
                    .fops = &g_full_fops,
                    .ctx = &bad_ctx,
                    .flags = ELIB_DRV_DEV_F_READABLE | (1u << 7),
                },
            },
        };
        static const elib_drv_dt_t bad_tree = { bad_nodes,
                                                ELIB_DRV_ARRAY_SIZE(bad_nodes) };

        ctx_reset(&bad_ctx);
        CHECK_EQ(elib_drv_init_tree(NULL, &bad_tree, g_nodes, 8u),
                 -ELIB_DRV_ERR_INVALID_PARAM);
        CHECK_EQ(bad_ctx.init_calls, 0);
        CHECK_EQ(elib_drv_deinit(), -ELIB_DRV_ERR_NOT_INITIALIZED);
    }
}

static void test_missing_fops_and_empty_tree(void)
{
    static fake_ctx_t empty_ctx;
    static const elib_drv_dt_node_t empty_nodes[] = {
    {
        .name = "none",
        .options = {
            .fops = &g_empty_fops,
            .ctx = &empty_ctx,
        },
    },
    {
        .name = "nullfops",
        .options = {
            .ctx = &empty_ctx,
        },
    }
};
    static const elib_drv_dt_t empty_tree = { empty_nodes, 2u };
    elib_drv_node_t *none;
    uint8_t b[1];

    ctx_reset(&empty_ctx);
    CHECK_EQ(elib_drv_init_tree(NULL, &empty_tree, g_nodes, 8u), 0);
    none = elib_drv_node_find("none");
    CHECK(none != NULL);
    CHECK_EQ(elib_drv_read(none, 0u, b, sizeof(b)), -ELIB_DRV_ERR_NOT_SUPPORTED);
    CHECK_EQ(elib_drv_write(none, 0u, b, sizeof(b)), -ELIB_DRV_ERR_NOT_SUPPORTED);
    CHECK_EQ(elib_drv_ioctl(none, 0u, NULL), -ELIB_DRV_ERR_NOT_SUPPORTED);
    CHECK_EQ(elib_drv_open(none, 0), 0);
    CHECK_EQ(elib_drv_close(none), 0);
    CHECK_EQ(elib_drv_deinit(), 0);

    {
        const elib_drv_dt_t empty = { NULL, 0u };
        CHECK_EQ(elib_drv_init_tree(NULL, &empty, NULL, 0u), 0);
        CHECK(elib_drv_node_find("x") == NULL);
        CHECK_EQ(elib_drv_node_foreach(NULL, NULL),
                 -ELIB_DRV_ERR_INVALID_PARAM);
        CHECK_EQ(elib_drv_deinit(), 0);
    }
}

static void test_controller_forwarding(void)
{
    static fake_ctx_t c2_ctx;
    static fake_ctx_t fdev_ctx;
    static const elib_drv_dt_node_t c2_children[] = {
    {
        .name = "fdev",
        .options = {
            .fops = &g_forward_fops,
            .ctx = &fdev_ctx,
            .controller = "c2",
        },
    }
};
    static const elib_drv_dt_node_t c2_nodes[] = {
    {
        .name = "c2",
        .children = c2_children,
        .child_count = 1u,
        .options = {
            .fops = &g_full_fops,
            .ctx = &c2_ctx,
        },
    }
};
    static const elib_drv_dt_t c2_tree = { c2_nodes, 1u };
    elib_drv_node_t *fdev;
    uint8_t buf[3];
    uint8_t out[2] = { 9u, 8u };

    ctx_reset(&c2_ctx);
    ctx_reset(&fdev_ctx);
    CHECK_EQ(elib_drv_init_tree(NULL, &c2_tree, g_nodes, 8u), 0);
    fdev = elib_drv_node_find("fdev");
    CHECK(fdev != NULL);
    CHECK(elib_drv_node_controller(fdev) == elib_drv_node_find("c2"));
    CHECK_EQ(elib_drv_read(fdev, 0u, buf, sizeof(buf)), (int)sizeof(buf));
    CHECK_EQ(c2_ctx.read_calls, 1);
    CHECK_EQ(fdev_ctx.read_calls, 0);
    CHECK_EQ(elib_drv_write(fdev, 0u, out, sizeof(out)), (int)sizeof(out));
    CHECK_EQ(c2_ctx.write_calls, 1);
    CHECK_EQ(elib_drv_deinit(), 0);

    {
        static const elib_drv_dt_node_t lonely[] = {
    {
        .name = "lonely",
        .options = {
            .fops = &g_forward_fops,
            .ctx = &fdev_ctx,
        },
    }
};
        static const elib_drv_dt_t lonely_tree = { lonely, 1u };

        ctx_reset(&fdev_ctx);
        CHECK_EQ(elib_drv_init_tree(NULL, &lonely_tree, g_nodes, 8u), 0);
        fdev = elib_drv_node_find("lonely");
        CHECK_EQ(elib_drv_read(fdev, 0u, buf, sizeof(buf)),
                 -ELIB_DRV_ERR_NOT_FOUND);
        CHECK_EQ(elib_drv_deinit(), 0);
    }
}

static void test_ext_passthrough(void)
{
    static addr_cfg_t ext_dev_cfg;
    static fake_ctx_t ext_ctrl_ctx;
    static const elib_drv_dt_node_t ext_children[] = {
    {
        .name = "eeprom",
        .options = {
            .fops = &g_forward_addr_fops,
            .ctx = &ext_dev_cfg,
            .controller = "i2cx",
        },
    }
};
    static const elib_drv_dt_node_t ext_roots[] = {
    {
        .name = "i2cx",
        .children = ext_children,
        .child_count = ELIB_DRV_ARRAY_SIZE(ext_children),
        .options = {
            .fops = &g_full_fops,
            .ctx = &ext_ctrl_ctx,
        },
    }
};
    static const elib_drv_dt_t ext_tree = {
        ext_roots, ELIB_DRV_ARRAY_SIZE(ext_roots)
    };
    elib_drv_node_t *ctrl;
    elib_drv_node_t *dev;
    uint8_t buf[4];
    uint8_t out[4] = { 1u, 2u, 3u, 4u };

    CHECK_EQ(ELIB_DRV_EXT_DEFAULT, 0u);

    ctx_reset(&ext_ctrl_ctx);
    ext_dev_cfg.addr = 0x50u;
    CHECK_EQ(elib_drv_init_tree(NULL, &ext_tree, g_nodes, 8u), 0);

    ctrl = elib_drv_node_find("i2cx");
    dev = elib_drv_node_find("eeprom");
    CHECK(ctrl != NULL && dev != NULL);

    /* direct controller I/O: ext reaches the fops untouched */
    CHECK_EQ(elib_drv_read(ctrl, 0xA5u, buf, sizeof(buf)),
             (int)sizeof(buf));
    CHECK_EQ(ext_ctrl_ctx.last_ext, 0xA5u);

    CHECK_EQ(elib_drv_write(ctrl, 0x5Au, out, sizeof(out)),
             (int)sizeof(out));
    CHECK_EQ(ext_ctrl_ctx.last_ext, 0x5Au);

    /* device forwards its own configured address as ext */
    ext_ctrl_ctx.last_ext = 0u;
    CHECK_EQ(elib_drv_read(dev, ELIB_DRV_EXT_DEFAULT, buf, sizeof(buf)),
             (int)sizeof(buf));
    CHECK_EQ(ext_ctrl_ctx.read_calls, 2);
    CHECK_EQ(ext_ctrl_ctx.last_ext, 0x50u);

    /* the device's incoming ext is ignored by its own driver */
    CHECK_EQ(elib_drv_read(dev, 0xFFu, buf, sizeof(buf)),
             (int)sizeof(buf));
    CHECK_EQ(ext_ctrl_ctx.last_ext, 0x50u);

    CHECK_EQ(elib_drv_deinit(), 0);
}

static void test_foreach_and_stop(void)
{
    int count = 0;

    reset_all();
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes, 8u), 0);
    CHECK_EQ(elib_drv_node_foreach(foreach_count_cb, &count), 0);
    CHECK_EQ(count, 4);

    count = 0;
    CHECK_EQ(elib_drv_node_foreach(foreach_stop_cb, &count), 11);
    CHECK_EQ(count, 2);
    CHECK_EQ(elib_drv_deinit(), 0);
}

static void test_port_and_node_lock(void)
{
    elib_drv_node_t *d0;
    uint8_t buf[1];

    reset_all();
    reset_port();
    CHECK_EQ(elib_drv_init_tree(&g_fake_port, &g_basic_tree, g_nodes, 8u), 0);
    CHECK_EQ(g_mutex_create_calls, 4);

    d0 = elib_drv_node_find("d0");
    CHECK_EQ(elib_drv_read(d0, 0u, buf, sizeof(buf)), (int)sizeof(buf));
    CHECK(g_mutex_lock_calls > 0);
    CHECK_EQ(g_mutex_lock_calls, g_mutex_unlock_calls);

    /* d0 has lock_timeout_ms = 0: the framework must pass it through VERBATIM
     * and never rewrite it to ELIB_DRV_WAIT_FOREVER. */
    CHECK_EQ(g_mutex_last_timeout, 0u);

    g_mutex_lock_calls = 0;
    g_mutex_unlock_calls = 0;
    CHECK_EQ(elib_drv_node_lock(d0, 5u), 0);
    CHECK_EQ(elib_drv_node_unlock(d0), 0);
    CHECK_EQ(g_mutex_lock_calls, 1);
    CHECK_EQ(g_mutex_unlock_calls, 1);
    CHECK_EQ(g_mutex_last_timeout, 5u);

    /* 0 stays 0 -- the port decides what 0 means */
    CHECK_EQ(elib_drv_node_lock(d0, 0u), 0);
    CHECK_EQ(g_mutex_last_timeout, 0u);
    CHECK_EQ(elib_drv_node_unlock(d0), 0);

    /* ELIB_DRV_WAIT_FOREVER is just a value handed to the port unchanged */
    CHECK_EQ(elib_drv_node_lock(d0, ELIB_DRV_WAIT_FOREVER), 0);
    CHECK_EQ(g_mutex_last_timeout, ELIB_DRV_WAIT_FOREVER);
    CHECK_EQ(elib_drv_node_unlock(d0), 0);

    g_mutex_lock_fail = 1;
    CHECK_EQ(elib_drv_read(d0, 0u, buf, sizeof(buf)),
             -ELIB_DRV_ERR_LOCK);
    g_mutex_lock_fail = 0;

    CHECK_EQ(elib_drv_deinit(), 0);

    reset_port();
    g_mutex_create_fail = 1;
    CHECK_EQ(elib_drv_init_tree(&g_fake_port, &g_basic_tree, g_nodes, 8u),
             -ELIB_DRV_ERR_LOCK);
    CHECK_EQ(elib_drv_deinit(), -ELIB_DRV_ERR_NOT_INITIALIZED);

    reset_port();
    CHECK_EQ(elib_drv_init_tree(&g_fake_port, &g_basic_tree, g_nodes, 8u), 0);
    CHECK_EQ(elib_drv_deinit(), 0);
}

static void test_lock_disabled_node(void)
{
    static fake_ctx_t free_ctx;
    static fake_ctx_t bus_ctx;
    static fake_ctx_t dev_ctx;
    /* nl_dev is lock_disabled and forwards to a LOCKED controller: in task
     * context the device itself never touches a mutex while the controller
     * still serialises the bus. */
    static const elib_drv_dt_node_t bus_children[] = {
    {
        .name = "nl_dev",
        .options = {
            .fops = &g_forward_fops,
            .ctx = &dev_ctx,
            .controller = "locked_bus",
            .lock_disabled = 1u,
        },
    }
};
    static const elib_drv_dt_node_t nl_roots[] = {
    {
        .name = "nl_free",
        .options = {
            .fops = &g_full_fops,
            .ctx = &free_ctx,
            .lock_disabled = 1u,
        },
    },
    {
        .name = "locked_bus",
        .children = bus_children,
        .child_count = ELIB_DRV_ARRAY_SIZE(bus_children),
        .options = {
            .fops = &g_full_fops,
            .ctx = &bus_ctx,
            .lock_timeout_ms = 100u,
        },
    }
};
    static const elib_drv_dt_t nl_tree = {
        nl_roots, ELIB_DRV_ARRAY_SIZE(nl_roots)
    };
    elib_drv_node_t *nl_free;
    elib_drv_node_t *nl_dev;
    elib_drv_node_t *locked_bus;
    uint8_t buf[4];

    reset_port();
    ctx_reset(&free_ctx);
    ctx_reset(&bus_ctx);
    ctx_reset(&dev_ctx);
    CHECK_EQ(elib_drv_init_tree(&g_fake_port, &nl_tree, g_nodes, 8u), 0);

    /* only locked_bus got a mutex: 3 nodes, 2 of them lock_disabled */
    CHECK_EQ(g_mutex_create_calls, 1);

    nl_free = elib_drv_node_find("nl_free");
    nl_dev = elib_drv_node_find("nl_dev");
    locked_bus = elib_drv_node_find("locked_bus");
    CHECK(nl_free != NULL && nl_dev != NULL && locked_bus != NULL);

    /* lock_disabled node: I/O works and never touches the mutex */
    g_mutex_lock_calls = 0;
    g_mutex_unlock_calls = 0;
    CHECK_EQ(elib_drv_read(nl_free, ELIB_DRV_EXT_DEFAULT, buf, sizeof(buf)),
             (int)sizeof(buf));
    CHECK_EQ(elib_drv_write(nl_free, ELIB_DRV_EXT_DEFAULT, buf, sizeof(buf)),
             (int)sizeof(buf));
    CHECK_EQ(elib_drv_ioctl(nl_free, ELIB_DRV_IOC(1u, 1u), NULL), 0);
    CHECK_EQ(g_mutex_lock_calls, 0);
    CHECK_EQ(g_mutex_unlock_calls, 0);

    /* node_lock/node_unlock are no-ops returning 0 on such a node */
    CHECK_EQ(elib_drv_node_lock(nl_free, 50u), 0);
    CHECK_EQ(elib_drv_node_unlock(nl_free), 0);
    CHECK_EQ(g_mutex_lock_calls, 0);
    CHECK_EQ(g_mutex_unlock_calls, 0);

    /* open/close skip the mutex too */
    CHECK_EQ(elib_drv_open(nl_free, 0u), 0);
    CHECK_EQ(elib_drv_close(nl_free), 0);
    CHECK_EQ(g_mutex_lock_calls, 0);
    CHECK_EQ(g_mutex_unlock_calls, 0);

    /* the locked node still locks exactly once per call */
    g_mutex_lock_calls = 0;
    g_mutex_unlock_calls = 0;
    CHECK_EQ(elib_drv_read(locked_bus, ELIB_DRV_EXT_DEFAULT, buf, sizeof(buf)),
             (int)sizeof(buf));
    CHECK_EQ(g_mutex_lock_calls, 1);
    CHECK_EQ(g_mutex_unlock_calls, 1);

    /* mixed chain: lock_disabled device adds no lock of its own, the locked
     * controller takes exactly one */
    g_mutex_lock_calls = 0;
    g_mutex_unlock_calls = 0;
    bus_ctx.read_calls = 0;
    CHECK_EQ(elib_drv_read(nl_dev, ELIB_DRV_EXT_DEFAULT, buf, sizeof(buf)),
             (int)sizeof(buf));
    CHECK_EQ(g_mutex_lock_calls, 1);
    CHECK_EQ(g_mutex_unlock_calls, 1);
    CHECK_EQ(dev_ctx.read_calls, 0);
    CHECK_EQ(bus_ctx.read_calls, 1);

    CHECK_EQ(elib_drv_deinit(), 0);
    /* only the one created lock was destroyed */
    CHECK_EQ(g_mutex_destroy_calls, 1);

    /* bare metal (NULL port): same behaviour, nothing created or touched */
    reset_port();
    ctx_reset(&free_ctx);
    ctx_reset(&bus_ctx);
    ctx_reset(&dev_ctx);
    CHECK_EQ(elib_drv_init_tree(NULL, &nl_tree, g_nodes, 8u), 0);
    CHECK_EQ(g_mutex_create_calls, 0);
    nl_free = elib_drv_node_find("nl_free");
    CHECK_EQ(elib_drv_read(nl_free, ELIB_DRV_EXT_DEFAULT, buf, sizeof(buf)),
             (int)sizeof(buf));
    CHECK_EQ(g_mutex_lock_calls, 0);
    CHECK_EQ(elib_drv_deinit(), 0);
    CHECK_EQ(g_mutex_destroy_calls, 0);
}

static void test_status_disabled_leaf(void)
{
    static fake_ctx_t on_ctx;
    static fake_ctx_t off_ctx;
    static const elib_drv_dt_node_t nodes[] = {
        {
            .name = "on",
            .options = {
                .fops = &g_full_fops,
                .ctx = &on_ctx,
            },
        },
        {
            .name = "off",
            .status = ELIB_DRV_STATUS_DISABLED,
            .options = {
                .fops = &g_full_fops,
                .ctx = &off_ctx,
            },
        },
    };
    static const elib_drv_dt_t tree = { nodes, ELIB_DRV_ARRAY_SIZE(nodes) };
    uint32_t count = 0u;

    reset_all();
    ctx_reset(&on_ctx);
    ctx_reset(&off_ctx);

    CHECK_EQ(elib_drv_dt_node_count(&tree, &count), 0);
    CHECK_EQ(count, 1u);

    CHECK_EQ(elib_drv_init_tree(NULL, &tree, g_nodes, 8u), 0);
    CHECK_EQ(on_ctx.init_calls, 1);
    CHECK_EQ(off_ctx.init_calls, 0);

    CHECK(elib_drv_node_find("on") != NULL);
    CHECK(elib_drv_node_find("off") == NULL);
    CHECK(elib_drv_of_find("off") == NULL);

    CHECK_EQ(elib_drv_deinit(), 0);
    CHECK_EQ(off_ctx.deinit_calls, 0);
}

static void test_status_disabled_subtree(void)
{
    static fake_ctx_t bus_ctx;
    static fake_ctx_t dev1_ctx;
    static fake_ctx_t dev2_ctx;
    static fake_ctx_t live_ctx;
    static const elib_drv_dt_node_t dead_children[] = {
        {
            .name = "dev1",
            .options = {
                .fops = &g_full_fops,
                .ctx = &dev1_ctx,
            },
        },
        {
            .name = "dev2",
            .options = {
                .fops = &g_full_fops,
                .ctx = &dev2_ctx,
            },
        },
    };
    static const elib_drv_dt_node_t roots[] = {
        {
            .name = "dead_bus",
            .status = ELIB_DRV_STATUS_DISABLED,
            .children = dead_children,
            .child_count = ELIB_DRV_ARRAY_SIZE(dead_children),
            .options = {
                .fops = &g_full_fops,
                .ctx = &bus_ctx,
            },
        },
        {
            .name = "live",
            .options = {
                .fops = &g_full_fops,
                .ctx = &live_ctx,
            },
        },
    };
    static const elib_drv_dt_t tree = { roots, ELIB_DRV_ARRAY_SIZE(roots) };
    uint32_t count = 0u;

    reset_all();
    ctx_reset(&bus_ctx);
    ctx_reset(&dev1_ctx);
    ctx_reset(&dev2_ctx);
    ctx_reset(&live_ctx);

    CHECK_EQ(elib_drv_dt_node_count(&tree, &count), 0);
    CHECK_EQ(count, 1u);

    CHECK_EQ(elib_drv_init_tree(NULL, &tree, g_nodes, 8u), 0);
    CHECK_EQ(bus_ctx.init_calls, 0);
    CHECK_EQ(dev1_ctx.init_calls, 0);
    CHECK_EQ(dev2_ctx.init_calls, 0);
    CHECK_EQ(live_ctx.init_calls, 1);

    CHECK(elib_drv_node_find("dead_bus") == NULL);
    CHECK(elib_drv_node_find("dev1") == NULL);
    CHECK(elib_drv_node_find("dev2") == NULL);
    CHECK(elib_drv_node_find("live") != NULL);
    CHECK(elib_drv_of_find("dev1") == NULL);

    CHECK_EQ(elib_drv_deinit(), 0);
}

static void test_status_all_disabled(void)
{
    static fake_ctx_t a_ctx;
    static fake_ctx_t b_ctx;
    static const elib_drv_dt_node_t roots[] = {
        {
            .name = "a",
            .status = ELIB_DRV_STATUS_DISABLED,
            .options = {
                .fops = &g_full_fops,
                .ctx = &a_ctx,
            },
        },
        {
            .name = "b",
            .status = ELIB_DRV_STATUS_DISABLED,
            .options = {
                .fops = &g_full_fops,
                .ctx = &b_ctx,
            },
        },
    };
    static const elib_drv_dt_t tree = { roots, ELIB_DRV_ARRAY_SIZE(roots) };
    uint32_t count = 99u;

    reset_all();
    ctx_reset(&a_ctx);
    ctx_reset(&b_ctx);

    CHECK_EQ(elib_drv_dt_node_count(&tree, &count), 0);
    CHECK_EQ(count, 0u);

    /* an all-disabled tree behaves exactly like an empty one */
    CHECK_EQ(elib_drv_init_tree(NULL, &tree, NULL, 0u), 0);
    CHECK(elib_drv_node_find("a") == NULL);
    CHECK_EQ(elib_drv_deinit(), 0);

    CHECK_EQ(a_ctx.init_calls, 0);
    CHECK_EQ(b_ctx.init_calls, 0);
}

static void test_status_enabled_child_of_disabled_controller(void)
{
    static fake_ctx_t ctrl_ctx;
    static fake_ctx_t dev_ctx;
    static const elib_drv_dt_node_t roots[] = {
        {
            .name = "dead_ctrl",
            .status = ELIB_DRV_STATUS_DISABLED,
            .options = {
                .fops = &g_full_fops,
                .ctx = &ctrl_ctx,
            },
        },
        {
            .name = "dev",
            .options = {
                .fops = &g_full_fops,
                .ctx = &dev_ctx,
                .controller = "dead_ctrl",
            },
        },
    };
    static const elib_drv_dt_t tree = { roots, ELIB_DRV_ARRAY_SIZE(roots) };

    reset_all();
    ctx_reset(&ctrl_ctx);
    ctx_reset(&dev_ctx);

    /* the enabled device points at a disabled controller: dangling reference */
    CHECK_EQ(elib_drv_init_tree(NULL, &tree, g_nodes, 8u),
             -ELIB_DRV_ERR_NOT_FOUND);
    CHECK_EQ(elib_drv_deinit(), -ELIB_DRV_ERR_NOT_INITIALIZED);
}

static void test_status_child_count(void)
{
    static fake_ctx_t p_ctx;
    static fake_ctx_t k1_ctx;
    static fake_ctx_t k2_ctx;
    static const elib_drv_dt_node_t kids[] = {
        {
            .name = "k1",
            .options = {
                .fops = &g_full_fops,
                .ctx = &k1_ctx,
            },
        },
        {
            .name = "k2",
            .status = ELIB_DRV_STATUS_DISABLED,
            .options = {
                .fops = &g_full_fops,
                .ctx = &k2_ctx,
            },
        },
    };
    static const elib_drv_dt_node_t roots[] = {
        {
            .name = "p",
            .children = kids,
            .child_count = ELIB_DRV_ARRAY_SIZE(kids),
            .options = {
                .fops = &g_full_fops,
                .ctx = &p_ctx,
            },
        },
    };
    static const elib_drv_dt_t tree = { roots, ELIB_DRV_ARRAY_SIZE(roots) };
    elib_drv_node_t *parent;

    reset_all();
    ctx_reset(&p_ctx);
    ctx_reset(&k1_ctx);
    ctx_reset(&k2_ctx);

    CHECK_EQ(elib_drv_init_tree(NULL, &tree, g_nodes, 8u), 0);
    parent = elib_drv_node_find("p");
    CHECK(parent != NULL);
    /* one of the two children is disabled, so the live count is 1 */
    CHECK_EQ(elib_drv_node_child_count(parent), 1u);
    CHECK(elib_drv_node_find("k2") == NULL);

    CHECK_EQ(elib_drv_deinit(), 0);
}

static void test_logging(void)
{
#if ELIB_DRV_LOG_ENABLE
    size_t len;
#endif

    reset_all();
    log_clear();
    CHECK_EQ(elib_drv_set_log(log_capture, ELIB_DRV_LOG_NEWLINE_LF), 0);
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes, 8u), 0);
    CHECK_EQ(elib_drv_deinit(), 0);
#if ELIB_DRV_LOG_ENABLE
    len = strlen(g_log);
    CHECK(len > 0u);
    CHECK(g_log[len - 1u] == '\n');
    CHECK(strstr(g_log, "init tree") != NULL);
    CHECK(strstr(g_log, "deinit done") != NULL);
#endif

    log_clear();
    CHECK_EQ(elib_drv_set_log(log_capture, ELIB_DRV_LOG_NEWLINE_CRLF), 0);
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes, 8u), 0);
    CHECK_EQ(elib_drv_deinit(), 0);
#if ELIB_DRV_LOG_ENABLE
    len = strlen(g_log);
    CHECK(len >= 2u);
    CHECK(g_log[len - 1u] == '\n');
    CHECK(g_log[len - 2u] == '\r');
#endif

    log_clear();
    CHECK_EQ(elib_drv_set_log(log_capture, ELIB_DRV_LOG_NEWLINE_NONE), 0);
    CHECK_EQ(elib_drv_init_tree(NULL, &g_basic_tree, g_nodes, 8u), 0);
    CHECK_EQ(elib_drv_deinit(), 0);
#if ELIB_DRV_LOG_ENABLE
    len = strlen(g_log);
    CHECK(len > 0u);
    CHECK(g_log[len - 1u] != '\n');
#endif

    CHECK_EQ(elib_drv_set_log(NULL, ELIB_DRV_LOG_NEWLINE_LF), 0);
    CHECK_EQ(elib_drv_set_log(NULL, 3u), -ELIB_DRV_ERR_INVALID_PARAM);
}

static void test_api_when_not_initialized(void)
{
    uint8_t b[1];
    uint32_t id = 5u;

    (void)elib_drv_deinit();
    CHECK(elib_drv_node_find("x") == NULL);
    CHECK(elib_drv_of_find("x") == NULL);
    CHECK(elib_drv_node_by_id(0u) == NULL);
    CHECK_EQ(elib_drv_node_id("x", &id), -ELIB_DRV_ERR_NOT_INITIALIZED);
    CHECK_EQ(id, ELIB_DRV_NODE_ID_INVALID);
    CHECK_EQ(elib_drv_read(NULL, 0u, b, sizeof(b)),
             -ELIB_DRV_ERR_NOT_INITIALIZED);
    CHECK_EQ(elib_drv_open(NULL, 0), -ELIB_DRV_ERR_NOT_INITIALIZED);
    CHECK_EQ(elib_drv_node_foreach(NULL, NULL),
             -ELIB_DRV_ERR_NOT_INITIALIZED);
}

int main(void)
{
    (void)setvbuf(stdout, NULL, _IONBF, 0);
    RUN_TEST(test_dt_node_count);
    RUN_TEST(test_init_basic);
    RUN_TEST(test_node_id_lookup);
    RUN_TEST(test_lazy_cache_pattern);
    RUN_TEST(test_init_auto_all_and_reinit);
    RUN_TEST(test_controller_chain_and_cycle);
    RUN_TEST(test_init_failure_rollback);
    RUN_TEST(test_tree_validation);
    RUN_TEST(test_io_without_open);
    RUN_TEST(test_exclusive_and_failure);
    RUN_TEST(test_access_flags);
    RUN_TEST(test_missing_fops_and_empty_tree);
    RUN_TEST(test_controller_forwarding);
    RUN_TEST(test_ext_passthrough);
    RUN_TEST(test_foreach_and_stop);
    RUN_TEST(test_port_and_node_lock);
    RUN_TEST(test_lock_disabled_node);
    RUN_TEST(test_status_disabled_leaf);
    RUN_TEST(test_status_disabled_subtree);
    RUN_TEST(test_status_all_disabled);
    RUN_TEST(test_status_enabled_child_of_disabled_controller);
    RUN_TEST(test_status_child_count);
    RUN_TEST(test_logging);
    RUN_TEST(test_api_when_not_initialized);

    if (g_failures == 0) {
        printf("ALL PASSED (%d checks)\n", g_checks);
        return 0;
    }
    printf("FAILED: %d failure(s) out of %d checks\n", g_failures, g_checks);
    return 1;
}
