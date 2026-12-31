#include <stdint.h>
#include <cstdlib>
#include <cstring>

#include <rte_ethdev.h>
#include <rte_malloc.h>

#include "dp_ctx.h"
#include "dp_const.h"
#include "Interface/dp_intf.h"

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
    uint32_t tx_ring_mbufs = 0;
    struct rte_eth_dev_info dev_info;

    for (uint16_t pid = 0; pid < n_ports; pid++) {
        int socket_id = rte_eth_dev_socket_id(pid);
        int port_numa = socket_id < 0 ? DEFAULT_NUMA_NODE : socket_id;

        if (port_numa != numa_node)
            continue;

        if (rte_eth_dev_info_get(pid, &dev_info) != 0)
            continue;

        rx_ring_mbufs += (uint32_t)dev_info.max_rx_queues * DP_DPDK_RX_RING_SIZE;
        tx_ring_mbufs += (uint32_t)dev_info.max_tx_queues * DP_DPDK_TX_RING_SIZE;
    }

    uint32_t total = rx_ring_mbufs + tx_ring_mbufs + DP_MBUF_POOL_GRACE;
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

    ll_event_dispatcher_run(dp_ctx->dp_ev_dis, LL_EV_DIS_MODE_EVENT);

    /* Initialize packet mbuf memory pools for all Numa Nodes */
    dp_init_pkt_mbuf_memory_pools(dp_ctx);
}

/* Initialize spinlocks per Tx Queue */
static void 
dp_init_tx_q_spinlocks (dp_intf_t *dp_intf,
                        int port_numa_node, 
                        uint16_t max_tx_queues) {

    uint16_t i;
    assert (dp_intf->tx_q_spinlock == NULL);

    /* Allocate an Array */
    dp_intf->tx_q_spinlock = (rte_spinlock_t **)rte_calloc_socket(
                    NULL,  
                    max_tx_queues, 
                    sizeof (rte_spinlock_t *),
                    RTE_CACHE_LINE_SIZE, port_numa_node);

    assert (dp_intf->tx_q_spinlock);

    /* Now allocate actual spinlocks*/
    for (i = 0; i <  max_tx_queues; i++) {

        dp_intf->tx_q_spinlock[i] = (rte_spinlock_t *)rte_malloc_socket(
                    NULL,
                    sizeof (rte_spinlock_t ),
                    RTE_CACHE_LINE_SIZE, port_numa_node);
        
        assert (dp_intf->tx_q_spinlock[i]);
        rte_spinlock_init(dp_intf->tx_q_spinlock[i]);
    }
}

/*
 * dpdk_port_configure - Initialize and start a single DPDK-managed Ethernet port.
 *
 * Follows the standard DPDK port initialization lifecycle:
 *   1. Validate port existence
 *   2. Query hardware capabilities (max queues, offloads, etc.)
 *   3. Configure the device with the desired number of RX/TX queues
 *   4. Clamp descriptor ring sizes to hardware-supported values
 *   5. Resolve NUMA node affinity for memory allocation
 *   6. Allocate RX queues (each backed by the shared mbuf_pool)
 *   7. Allocate TX queues
 *   8. Start the device (NIC begins receiving/transmitting)
 *   9. Enable promiscuous mode so all wire traffic is visible
 *
 * @dp_intf   : datapath interface object (used for logging)
 * @port_id   : DPDK port identifier
 * @mbuf_pool : pre-allocated packet buffer pool shared across all RX queues
 */
static void 
dpdk_port_configure(dp_intf_t *dp_intf,
                    uint16_t port_id, 
                    struct rte_mempool *mbuf_pool) {

    int rc;
    uint16_t port_numa_node;
    uint16_t nb_rxd = DP_DPDK_RX_RING_SIZE;
    uint16_t nb_txd = DP_DPDK_TX_RING_SIZE;

    struct rte_eth_conf port_conf;
    struct rte_eth_dev_info dev_info;

    assert (mbuf_pool);

    cprintf ("%s: Configuring NIC:%s(%u) ...\n",  __FUNCTION__, dp_intf->if_name, port_id);

    /* Step 1: Sanity check — confirm port_id maps to a recognized DPDK device */
    assert (rte_eth_dev_is_valid_port(port_id));

    /* Zero-initialize configs; a zeroed port_conf selects driver defaults
       (no RSS, no offloads, no VLAN filtering) */
    memset (&port_conf, 0, sizeof(port_conf));
    memset (&dev_info, 0, sizeof(dev_info));

    /* Step 2: Query NIC/driver capabilities — we need max_rx_queues and
       max_tx_queues to know how many queues the hardware supports */
    rte_eth_dev_info_get(port_id, &dev_info);

    /* Step 3: Device-level configuration. Tells the driver how many RX/TX
       queues to allocate (we request the hardware maximum) and applies
       the global port settings from port_conf. Must be called before any
       queue setup. Transitions port state: UNUSED -> CONFIGURED */
    rc = rte_eth_dev_configure(port_id, 
                            dev_info.max_rx_queues, 
                            dev_info.max_tx_queues, &port_conf);
    assert (!rc);

    dp_intf->dpdk_max_rx_queues = dev_info.max_rx_queues;
    dp_intf->dpdk_max_tx_queues = dev_info.max_tx_queues;

    /* Step 4: The requested ring sizes (RX_RING_SIZE / TX_RING_SIZE) may
       not be exactly supported by the hardware. This call clamps nb_rxd
       and nb_txd to the nearest valid values the driver accepts */
    rc = rte_eth_dev_adjust_nb_rx_tx_desc(port_id, &nb_rxd, &nb_txd);
    assert(!rc);
    cprintf ("Intf : %s, Rx Ring Size : %u, Tx Ring Size : %u\n", 
        dp_intf->if_name, nb_rxd, nb_txd);

    /* Step 5: Determine NUMA node the NIC is attached to. Allocating ring
       buffers on the same NUMA node avoids expensive cross-socket memory
       access. Falls back to node 0 if the socket cannot be determined */
    int socket_id = rte_eth_dev_socket_id(port_id);
    port_numa_node = socket_id < 0 ? 0 : socket_id;

    /* Step 6: Set up all RX queues. Each queue gets a descriptor ring of
       nb_rxd entries on the port's NUMA node. The mbuf_pool supplies
       packet buffers where the NIC will DMA incoming frames */
    for (int i = 0; i < dev_info.max_rx_queues; i++)
    {
        rc = rte_eth_rx_queue_setup(port_id, i, nb_rxd,
                                    port_numa_node, 
                                    NULL, mbuf_pool);
        assert(!rc);
    }

    /* Step 7: Set up all TX queues. Same NUMA-aware allocation, but no
       mbuf_pool is needed — the application provides mbufs at send time */
    for (int i = 0; i < dev_info.max_tx_queues; i++)
    {
        rc = rte_eth_tx_queue_setup(port_id, i, nb_txd,
                                    port_numa_node, 
                                    NULL);
        assert(!rc);
    }

    #if 1
    dp_init_tx_q_spinlocks (dp_intf,
                            port_numa_node, 
                            dev_info.max_tx_queues);
    #endif

    /* Step 8: Start the device. Programs the hardware with all queue and
       config info from above. After this the NIC is live — it can receive
       and transmit packets. Transitions port state: CONFIGURED -> STARTED */
    rc = rte_eth_dev_start(port_id);
    assert(!rc);

    /* Step 9: Enable promiscuous mode — NIC accepts all packets on the
       wire, not just those matching its MAC address. Required for a
       TCP/IP stack that may handle traffic for multiple addresses,
       perform bridging, or need full wire visibility for debugging */
    rc = rte_eth_promiscuous_enable(port_id);
    assert(!rc);
}

void
DPDK_ConfigureInterfaces(dp_ctx_t *dp_ctx) {

    dp_intf_t *dp_intf;

    uint16_t port_cnt = 0;

    for (int _i = 0; _i < DP_MAX_INTF; _i++) {
        if (dp_ctx->intf_table[_i]) port_cnt++;
    }

    if (!port_cnt) return;

    for (int _i = 0; _i < DP_MAX_INTF; _i++) {

        dp_intf = dp_ctx->intf_table[_i];
        if (!dp_intf) continue;

        if (dp_intf->if_type != DP_INTF_TYPE_PHY) continue;

        uint16_t dpdk_port_id = dp_intf->port_id;
        int socket_id = rte_eth_dev_socket_id(dpdk_port_id);
        uint16_t port_numa_node = socket_id < 0 ? 0 : socket_id;

        dpdk_port_configure(dp_intf, dpdk_port_id,
            dp_ctx->mbuf_pools[port_numa_node]);
    }
}


