/* elib_drv_manager.c - device tree validation, handle filling and lifecycle */
#include "elib_drv_internal.h"

#include <string.h>

elib_drv_manager_t elib_drv_g_manager;

static int port_valid(const elib_drv_port_t *port)
{
    if (port == NULL) {
        return 1;
    }
    return port->mutex_create != NULL && port->mutex_destroy != NULL &&
           port->mutex_lock != NULL && port->mutex_unlock != NULL;
}

int elib_drv_lock_helper(void *lock, uint32_t timeout_ms)
{
    if (lock == NULL || elib_drv_g_manager.port == NULL) {
        return 0;
    }
    return (elib_drv_g_manager.port->mutex_lock(lock, timeout_ms) == 0)
               ? 0
               : -ELIB_DRV_ERR_LOCK;
}

void elib_drv_unlock_helper(void *lock)
{
    if (lock != NULL && elib_drv_g_manager.port != NULL) {
        (void)elib_drv_g_manager.port->mutex_unlock(lock);
    }
}

static void fill_handles(const elib_drv_dt_node_t *dt_nodes, uint32_t count,
                         elib_drv_node_t *out, uint32_t *index,
                         elib_drv_node_t *parent)
{
    uint32_t i;

    for (i = 0u; i < count; ++i) {
        elib_drv_node_t *handle;
        uint32_t enabled_children = 0u;
        uint32_t k;

        if (dt_nodes[i].status != ELIB_DRV_STATUS_ENABLED) {
            continue;   /* disabled node: it and its whole subtree are absent */
        }
        if (dt_nodes[i].children != NULL) {
            for (k = 0u; k < dt_nodes[i].child_count; ++k) {
                if (dt_nodes[i].children[k].status ==
                    ELIB_DRV_STATUS_ENABLED) {
                    ++enabled_children;
                }
            }
        }

        handle = &out[*index];
        handle->dt = &dt_nodes[i];
        handle->controller = parent;
        handle->lock = NULL;
        handle->child_count = enabled_children;
        handle->open_count = 0u;
        handle->init_order = 0u;
        handle->init_state = ELIB_DRV_NODE_INIT_NONE;
        ++(*index);

        if (dt_nodes[i].child_count > 0u) {
            fill_handles(dt_nodes[i].children, dt_nodes[i].child_count,
                         out, index, handle);
        }
    }
}

static int validate_names(const elib_drv_node_t *nodes, uint32_t count)
{
    uint32_t i, j;

    for (i = 0u; i < count; ++i) {
        const char *name = nodes[i].dt->name;

        if (name == NULL || name[0] == '\0') {
            return -ELIB_DRV_ERR_INVALID_PARAM;
        }
        for (j = 0u; j < i; ++j) {
            if (strcmp(nodes[j].dt->name, name) == 0) {
                return -ELIB_DRV_ERR_ALREADY_EXIST;
            }
        }
    }
    return 0;
}

static int validate_flags(const elib_drv_node_t *nodes, uint32_t count)
{
    uint32_t i;

    for (i = 0u; i < count; ++i) {
        /* flags is framework-owned: a typo'd bit must fail at init instead of
         * silently falling back to the "no access bit = unrestricted" rule. */
        if ((nodes[i].dt->options.flags & ~ELIB_DRV_DEV_F_MASK) != 0u) {
            return -ELIB_DRV_ERR_INVALID_PARAM;
        }
    }
    return 0;
}

static elib_drv_node_t *find_node_in_array(elib_drv_node_t *nodes,
                                           uint32_t count, const char *name)
{
    uint32_t i;

    if (name == NULL) {
        return NULL;
    }
    for (i = 0u; i < count; ++i) {
        if (nodes[i].dt->name != NULL &&
            strcmp(nodes[i].dt->name, name) == 0) {
            return &nodes[i];
        }
    }
    return NULL;
}

static int resolve_controllers(elib_drv_node_t *nodes, uint32_t count)
{
    uint32_t i;

    for (i = 0u; i < count; ++i) {
        const char *name = nodes[i].dt->options.controller;

        if (name == NULL) {
            continue;
        }
        if (name[0] == '\0') {
            return -ELIB_DRV_ERR_INVALID_PARAM;
        }

        {
            elib_drv_node_t *target =
                find_node_in_array(nodes, count, name);

            if (target == NULL) {
                return -ELIB_DRV_ERR_NOT_FOUND;
            }
            if (target == &nodes[i]) {
                return -ELIB_DRV_ERR_INVALID_PARAM;
            }
            nodes[i].controller = target;
        }
    }
    return 0;
}

static int init_node(elib_drv_node_t *node, uint32_t depth)
{
    int rc;

    if (node == NULL) {
        return -ELIB_DRV_ERR_INVALID_PARAM;
    }
    if (depth > ELIB_DRV_DT_MAX_DEPTH) {
        return -ELIB_DRV_ERR_INVALID_PARAM;
    }

    if (node->init_state == ELIB_DRV_NODE_INIT_DONE) {
        return 0;
    }
    if (node->init_state == ELIB_DRV_NODE_INIT_IN_PROGRESS) {
        return -ELIB_DRV_ERR_INVALID_PARAM;
    }

    node->init_state = ELIB_DRV_NODE_INIT_IN_PROGRESS;

    if (node->controller != NULL) {
        rc = init_node(node->controller, depth + 1u);
        if (rc != 0) {
            node->init_state = ELIB_DRV_NODE_INIT_NONE;
            return rc;
        }
    }

    if (node->dt->options.fops != NULL && node->dt->options.fops->init != NULL) {
        rc = node->dt->options.fops->init(node);
        if (rc != 0) {
            node->init_state = ELIB_DRV_NODE_INIT_NONE;
            return rc;
        }
    }

    node->init_order = ++elib_drv_g_manager.init_seq;
    node->init_state = ELIB_DRV_NODE_INIT_DONE;
    return 0;
}

static void destroy_locks(elib_drv_node_t *nodes, uint32_t count)
{
    uint32_t i;

    if (nodes == NULL || elib_drv_g_manager.port == NULL) {
        return;
    }
    for (i = 0u; i < count; ++i) {
        if (nodes[i].lock != NULL) {
            elib_drv_g_manager.port->mutex_destroy(nodes[i].lock);
            nodes[i].lock = NULL;
        }
    }
}

static void reset_manager(void)
{
    elib_drv_g_manager.initialized = 0u;
    elib_drv_g_manager.initializing = 0u;
    elib_drv_g_manager.port = NULL;
    elib_drv_g_manager.tree = NULL;
    elib_drv_g_manager.nodes = NULL;
    elib_drv_g_manager.node_count = 0u;
    elib_drv_g_manager.init_seq = 0u;
    /* log and log_eol deliberately survive init/deinit. */
}

static int rollback_init(elib_drv_manager_t *mgr, int error)
{
    uint32_t order = mgr->init_seq;

    while (order > 0u) {
        uint32_t i;

        for (i = 0u; i < mgr->node_count; ++i) {
            elib_drv_node_t *node = &mgr->nodes[i];

            if (node->init_order == order &&
                node->init_state == ELIB_DRV_NODE_INIT_DONE) {
                if (node->dt->options.fops != NULL &&
                    node->dt->options.fops->deinit != NULL) {
                    (void)node->dt->options.fops->deinit(node);
                }
                node->init_state = ELIB_DRV_NODE_INIT_NONE;
                node->init_order = 0u;
                break;
            }
        }
        --order;
    }

    destroy_locks(mgr->nodes, mgr->node_count);
    reset_manager();
    return error;
}

int elib_drv_init_tree(const elib_drv_port_t *port,
                       const elib_drv_dt_t *tree,
                       elib_drv_node_t *nodes,
                       uint32_t node_capacity)
{
    uint32_t node_count = 0u;
    uint32_t i = 0u;
    int rc;

    if (elib_drv_g_manager.initialized) {
        return -ELIB_DRV_ERR_ALREADY_INIT;
    }
    if (!port_valid(port)) {
        return -ELIB_DRV_ERR_INVALID_PARAM;
    }

    rc = elib_drv_dt_node_count(tree, &node_count);
    if (rc != 0) {
        return rc;
    }
    if (node_count > node_capacity ||
        (node_count > 0u && nodes == NULL)) {
        return -ELIB_DRV_ERR_NO_SLOT;
    }

    if (node_count == 0u) {
        elib_drv_g_manager.tree = tree;
        elib_drv_g_manager.nodes = nodes;
        elib_drv_g_manager.node_count = 0u;
        elib_drv_g_manager.init_seq = 0u;
        elib_drv_g_manager.port = port;
        elib_drv_g_manager.initialized = 1u;
        elib_drv_g_manager.initializing = 0u;
        ELIB_DRV_LOG_PLAIN("elib_drv: init tree (empty)");
        return 0;
    }

    fill_handles(tree->children, tree->child_count, nodes, &i, NULL);

    rc = validate_names(nodes, node_count);
    if (rc != 0) {
        return rc;
    }
    rc = validate_flags(nodes, node_count);
    if (rc != 0) {
        return rc;
    }
    rc = resolve_controllers(nodes, node_count);
    if (rc != 0) {
        return rc;
    }

    elib_drv_g_manager.port = port;
    for (i = 0u; i < node_count; ++i) {
        if (port == NULL) {
            continue;
        }
        if (nodes[i].dt->options.lock_disabled != 0u) {
            continue;              /* never locked: leave lock NULL */
        }
        nodes[i].lock = port->mutex_create(nodes[i].dt->name);
        if (nodes[i].lock == NULL) {
            destroy_locks(nodes, node_count);
            reset_manager();
            return -ELIB_DRV_ERR_LOCK;
        }
    }

    elib_drv_g_manager.tree = tree;
    elib_drv_g_manager.nodes = nodes;
    elib_drv_g_manager.node_count = node_count;
    elib_drv_g_manager.init_seq = 0u;
    elib_drv_g_manager.initialized = 1u;
    elib_drv_g_manager.initializing = 1u;

    ELIB_DRV_LOG("elib_drv: init tree (%u nodes)", node_count);

    for (i = 0u; i < node_count; ++i) {
        rc = init_node(&nodes[i], 1u);
        if (rc != 0) {
            ELIB_DRV_LOG("elib_drv: init failed node=%s rc=%d",
                         nodes[i].dt->name, rc);
            return rollback_init(&elib_drv_g_manager, rc);
        }
    }

    elib_drv_g_manager.initializing = 0u;
    ELIB_DRV_LOG_PLAIN("elib_drv: init done");
    return 0;
}

int elib_drv_deinit(void)
{
    elib_drv_manager_t *mgr = &elib_drv_g_manager;
    uint32_t i;
    uint32_t order;
    int first_error = 0;

    if (!mgr->initialized) {
        return -ELIB_DRV_ERR_NOT_INITIALIZED;
    }
    if (mgr->initializing) {
        return -ELIB_DRV_ERR_BUSY;
    }

    for (i = 0u; i < mgr->node_count; ++i) {
        if (mgr->nodes[i].open_count != 0u) {
            return -ELIB_DRV_ERR_BUSY;
        }
    }

    ELIB_DRV_LOG_PLAIN("elib_drv: deinit begin");

    order = mgr->init_seq;
    while (order > 0u) {
        for (i = 0u; i < mgr->node_count; ++i) {
            elib_drv_node_t *node = &mgr->nodes[i];

            if (node->init_order == order &&
                node->init_state == ELIB_DRV_NODE_INIT_DONE) {
                int rc = 0;

                if (node->dt->options.fops != NULL &&
                    node->dt->options.fops->deinit != NULL) {
                    rc = node->dt->options.fops->deinit(node);
                }
                if (rc != 0 && first_error == 0) {
                    first_error = rc;
                }
                node->init_state = ELIB_DRV_NODE_INIT_NONE;
                node->init_order = 0u;
                break;
            }
        }
        --order;
    }

    destroy_locks(mgr->nodes, mgr->node_count);
    reset_manager();
    ELIB_DRV_LOG_PLAIN("elib_drv: deinit done");
    return first_error;
}

/* Linear name scan shared by node_find() and node_id(). name must not be
 * NULL (both callers validate it). Returns 0 and writes the handle array
 * index on success, -ELIB_DRV_ERR_NOT_FOUND otherwise; *out_index is only
 * written on success. */
static int find_node_index(const char *name, uint32_t *out_index)
{
    uint32_t i;

    for (i = 0u; i < elib_drv_g_manager.node_count; ++i) {
        const elib_drv_node_t *node = &elib_drv_g_manager.nodes[i];

        if (node->dt->name != NULL && strcmp(node->dt->name, name) == 0) {
            *out_index = i;
            return 0;
        }
    }
    return -ELIB_DRV_ERR_NOT_FOUND;
}

elib_drv_node_t *elib_drv_node_find(const char *name)
{
    uint32_t index;

    if (!elib_drv_g_manager.initialized || name == NULL) {
        return NULL;
    }
    if (find_node_index(name, &index) != 0) {
        return NULL;
    }
    return &elib_drv_g_manager.nodes[index];
}

int elib_drv_node_id(const char *name, uint32_t *out_id)
{
    if (out_id == NULL) {
        return -ELIB_DRV_ERR_INVALID_PARAM;
    }

    /* Uniform invalid value: every failure path leaves this in place. */
    *out_id = ELIB_DRV_NODE_ID_INVALID;

    if (!elib_drv_g_manager.initialized) {
        return -ELIB_DRV_ERR_NOT_INITIALIZED;
    }
    if (name == NULL) {
        return -ELIB_DRV_ERR_INVALID_PARAM;
    }
    if (find_node_index(name, out_id) != 0) {
        return -ELIB_DRV_ERR_NOT_FOUND;
    }
    return 0;
}

elib_drv_node_t *elib_drv_node_by_id(uint32_t id)
{
    if (!elib_drv_g_manager.initialized ||
        id >= elib_drv_g_manager.node_count) {
        return NULL;
    }
    return &elib_drv_g_manager.nodes[id];
}

int elib_drv_node_foreach(int (*fn)(elib_drv_node_t *node, void *arg),
                          void *arg)
{
    uint32_t i;

    if (!elib_drv_g_manager.initialized) {
        return -ELIB_DRV_ERR_NOT_INITIALIZED;
    }
    if (fn == NULL) {
        return -ELIB_DRV_ERR_INVALID_PARAM;
    }

    for (i = 0u; i < elib_drv_g_manager.node_count; ++i) {
        int rc = fn(&elib_drv_g_manager.nodes[i], arg);

        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

int elib_drv_set_log(elib_drv_log_fn fn, uint32_t newline)
{
    const char *eol;

    switch (newline) {
    case ELIB_DRV_LOG_NEWLINE_NONE:
        eol = "";
        break;
    case ELIB_DRV_LOG_NEWLINE_LF:
        eol = "\n";
        break;
    case ELIB_DRV_LOG_NEWLINE_CRLF:
        eol = "\r\n";
        break;
    default:
        return -ELIB_DRV_ERR_INVALID_PARAM;
    }

    elib_drv_g_manager.log = fn;
    elib_drv_g_manager.log_eol = eol;
    return 0;
}
