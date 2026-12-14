#include <stdint.h>
#include <cstdlib>
#include <cstring>

#include <rte_ethdev.h>

#include "dp_ctx.h"
#include "dp_const.h"

#include "../libs/EventDispatcher/PubLockLessEvDis.h"
#include "../libs/Numa/Numa.h"
#include "dp-program/dp_prog_struct.h"
#include "dp-program/dp_prog_intf_struct.h"
#include "Interface/intf_const.h"

extern int cprintf(const char *fmt, ...);

extern void
cp2dp_process_dp_msg(dp_msg_t *dp_msg);

extern void cli_wq_cbk(ll_event_dispatcher_t *ev_dis, void *arg, uint32_t size);
extern void unified_cli_data_free(void *arg);

static void
cp2dp_wq_cbk(ll_event_dispatcher_t *ev_dis, void *arg, uint32_t size)
{
    (void)size;
    (void)ev_dis;
    cp2dp_process_dp_msg((dp_msg_t *)arg);
    free (arg);
}


static uint32_t
dp_mbuf_pool_max_size_for_numa(int numa_node)
{
    uint16_t n_ports = rte_eth_dev_count_avail();
    uint32_t rx_ring_mbufs = 0;
    struct rte_eth_dev_info dev_info;

    for (uint16_t pid = 0; pid < n_ports; pid++) {
        int socket_id = rte_eth_dev_socket_id(pid);
        int port_numa = socket_id < 0 ? DEFAULT_NUMA_NODE : socket_id;

        if (port_numa != numa_node)
            continue;

        if (rte_eth_dev_info_get(pid, &dev_info) != 0)
            continue;

        rx_ring_mbufs += (uint32_t)dev_info.max_rx_queues * DP_DPDK_RX_RING_SIZE;
    }

    uint32_t total = rx_ring_mbufs + DP_MBUF_POOL_GRACE;
    if (total < DP_MBUF_POOL_MIN_SIZE)
        total = DP_MBUF_POOL_MIN_SIZE;

    return total;
}

static void
dp_init_pkt_mbuf_memory_pools(dp_ctx_t *dp_ctx) {

    char mpool_name[64];

    uint8_t max_numa_nodes = system_get_max_numa_node_count ();

    dp_ctx->mbuf_pools = 
        (struct rte_mempool **) calloc (max_numa_nodes, sizeof (struct rte_mempool *));

    for (int i = 0; i < max_numa_nodes; i++) {

        uint32_t n_mbufs = dp_mbuf_pool_max_size_for_numa(i);

        memset (mpool_name, 0, sizeof (mpool_name));
        snprintf (mpool_name, 
            sizeof (mpool_name), 
            "MP_%s_%u", dp_ctx->dev_name, i);

        dp_ctx->mbuf_pools[i] = rte_pktmbuf_pool_create(
                    (const char *)mpool_name,
                    n_mbufs,
                    0,
                    0,
                    RTE_MBUF_DEFAULT_BUF_SIZE, i );

        if (!dp_ctx->mbuf_pools[i]) {
            cprintf ("%s : Error : Memory pool creation failed on Numa Node %d "
                     "(%u mbufs), err=%s\n",
                dp_ctx->dev_name, i, n_mbufs, rte_strerror(rte_errno));
            assert (0);
        }
    }
}

void 
init_dp_ctx(dp_ctx_t *dp_ctx, const char *dev_name)
{
    strncpy(dp_ctx->dev_name, dev_name, sizeof(dp_ctx->dev_name) -1);
    dp_ctx->dev_name[sizeof(dp_ctx->dev_name) - 1] = '\0';
    dp_ctx->dev_id = 0;
    dp_ctx->dp_ev_dis = ll_event_dispatcher_create("DP_EV_DIS", 0);

    /* Register all work-queues with the event dispatcher */
    dp_ctx->cp2dp_wq = ll_pkt_q_create(dp_ctx->dp_ev_dis,
                            cp2dp_wq_cbk,
                            LL_TASK_PRIORITY_CP_TO_DP,
                            NULL);

    dp_ctx->show_cli_wq = ll_pkt_q_create(dp_ctx->dp_ev_dis, 
        cli_wq_cbk, LL_TASK_PRIORITY_OPERATIONAL_CLI,
        unified_cli_data_free);

    ll_event_dispatcher_run(dp_ctx->dp_ev_dis);

    /* Initialize packet mbuf memory pools for all Numa Nodes */
    dp_init_pkt_mbuf_memory_pools(dp_ctx);
}