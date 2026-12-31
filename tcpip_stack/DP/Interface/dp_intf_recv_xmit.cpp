#include <stdint.h>
#include <stdlib.h>
#include <memory.h>
#include <stdio.h>
#include <pthread.h>
#include <ncurses.h>
#include <sched.h>

#include <rte_ethdev.h>
#include <rte_mbuf.h>
#include <rte_ether.h>
#include <rte_spinlock.h>

#include "../../libs/Numa/Numa.h"
#include "../../libs/EventDispatcher/PubLockLessEvDis.h"
#include "../dp_ctx.h"
#include "dp_intf.h"

#define MAX_PORTS_PER_CPU 16
#define DP_RX_BURST_SIZE  32
#define DP_TX_BURST_SIZE  32

extern dp_ctx_t dp_ctx;
extern int cprintf (const char *format, ...);

typedef struct cpu_port_map_ {

    uint8_t cpu_id;
    uint8_t numa_node_id;
    uint16_t port_ids[MAX_PORTS_PER_CPU];
    uint16_t port_count;
    bool running;       /* RX worker thread launched on cpu_id */

} cpu_port_map_t;

typedef struct cpu_tx_port_map_ {

    uint8_t cpu_id;     /* 0 : no TX worker on this node */
    uint8_t numa_node_id;

} cpu_tx_port_map_t;

/*
 * Build a mapping of CPU -> assigned port IDs.
 *
 * Algorithm:
 *   1. Discover NUMA topology: which CPUs sit on which NUMA node.
 *   2. For a given Core on the system, determine ports which shares the same NUMA node as that of core.
 *   3. Prepare the cpu_port_map_t object. Each port is assigned to exactly
 *      one CPU, and a node's ports are spread as evenly as possible over
 *      that node's CPUs. Ports on a node with no eligible CPU go to the
 *      least loaded CPU on another node.
 *   4. Exclude from port assignment :
 *        - core 0 (reserved for CP/DP mgmt threads), unless it is the only
 *          core of its NUMA node
 *        - the core running the TX worker of the node, as per tx_map
 *      On a single-core machine there is no choice : all physical ports,
 *      irrespective of their NUMA node, are mapped to that single core.
 *   5. Return the resulting cpu_port_map_t array (caller must free it).
 *
 * In-params:
 *   tx_map, tx_map_count – TX worker core of each NUMA node, as returned by
 *                    DPDK_run_TX_Worker_Threads (indexed by NUMA node id).
 *
 * Out-params:
 *   map_count_out  – number of entries in the returned array (one per CPU
 *                    that has at least one port assigned).
 *
 * Returns NULL on allocation failure or when there are no physical ports.
 */

static int
cpu_id_cmp (const void *a, const void *b) {

    return (int)(*(const uint8_t *)a) - (int)(*(const uint8_t *)b);
}

static cpu_port_map_t *
Linux_dpdk_build_cpu_port_map(dp_ctx_t *dp_ctx,
                              const cpu_tx_port_map_t *tx_map,
                              uint8_t tx_map_count,
                              uint16_t *map_count_out) {

    *map_count_out = 0;

    uint8_t numa_node_count = system_get_max_numa_node_count();

    /* Per-NUMA list of physical ports attached to that node */
    uint16_t (*numa_ports)[MAX_PORTS_PER_CPU] =
        (uint16_t (*)[MAX_PORTS_PER_CPU]) calloc (numa_node_count, sizeof (*numa_ports));
    uint8_t *numa_port_count = (uint8_t *) calloc (numa_node_count, sizeof (uint8_t));

    /* Per-NUMA list of CPUs attached to that node */
    uint8_t (*numa_cpus)[MAX_CPUS_PER_NUMA] =
        (uint8_t (*)[MAX_CPUS_PER_NUMA]) calloc (numa_node_count, sizeof (*numa_cpus));
    uint8_t *numa_cpu_count = (uint8_t *) calloc (numa_node_count, sizeof (uint8_t));

    cpu_port_map_t *map = NULL;

    if (!numa_ports || !numa_port_count || !numa_cpus || !numa_cpu_count) {
        goto done;
    }

    {
        /* Step 1 : Bucket physical ports by the NUMA node they are attached to */
        uint16_t total_ports = 0;

        for (int i = 0; i < DP_MAX_INTF; i++) {

            dp_intf_t *dp_intf = dp_ctx->intf_table[i];
            if (!dp_intf) continue;
            if (dp_intf->if_type != DP_INTF_TYPE_PHY) continue;

            uint8_t node = system_port_get_numa_node(dp_intf->port_id);

            /* Defensive : DPDK reported a node sysfs does not know about */
            if (node >= numa_node_count) node = 0;

            if (numa_port_count[node] >= MAX_PORTS_PER_CPU) continue;

            numa_ports[node][numa_port_count[node]++] = (uint16_t)dp_intf->port_id;
            total_ports++;
        }

        if (!total_ports) goto done;

        /* Step 2 : Discover NUMA topology : CPUs on each node */
        uint16_t total_cpus = 0;

        for (uint8_t node = 0; node < numa_node_count; node++) {

            numa_cpu_count[node] = system_get_cpus_per_numa_nodes(node, numa_cpus[node]);

            /* readdir() order is arbitrary; keep CPU ids in ascending order */
            qsort (numa_cpus[node], numa_cpu_count[node], sizeof (uint8_t), cpu_id_cmp);

            total_cpus += numa_cpu_count[node];
        }

        /* Upper bound on number of entries : one per CPU */
        map = (cpu_port_map_t *) calloc (total_cpus ? total_cpus : 1, sizeof (cpu_port_map_t));
        if (!map) goto done;

        /* Single-core machine (or CPU topology could not be read) : no
           choice, map all physical ports, from every NUMA node, onto the
           only core available */
        if (total_cpus <= 1) {

            cpu_port_map_t *entry = &map[0];
            entry->cpu_id = 0;
            entry->numa_node_id = 0;

            for (uint8_t node = 0; node < numa_node_count; node++) {
                if (numa_cpu_count[node]) {
                    entry->cpu_id = numa_cpus[node][0];
                    entry->numa_node_id = node;
                }
            }

            for (uint8_t node = 0; node < numa_node_count; node++) {
                for (uint8_t p = 0; p < numa_port_count[node]; p++) {
                    if (entry->port_count >= MAX_PORTS_PER_CPU) break;
                    entry->port_ids[entry->port_count++] = numa_ports[node][p];
                }
            }

            *map_count_out = 1;
            goto done;
        }

        /* Step 3a : One (empty) entry per eligible CPU, grouped by NUMA
           node in ascending CPU order */
        uint16_t map_count = 0;

        for (uint8_t node = 0; node < numa_node_count; node++) {

            uint8_t tx_cpu = (tx_map && node < tx_map_count) ? tx_map[node].cpu_id : 0;

            for (uint8_t c = 0; c < numa_cpu_count[node]; c++) {

                uint8_t cpu_id = numa_cpus[node][c];

                /* Step 4 : Exclude core 0, reserved for CP/DP mgmt threads,
                   unless the node has no other core to offer */
                if (cpu_id == 0 && numa_cpu_count[node] > 1) continue;

                /* Step 4 : Exclude the core dedicated to the TX worker */
                if (tx_cpu && cpu_id == tx_cpu) continue;

                cpu_port_map_t *entry = &map[map_count++];
                entry->cpu_id = cpu_id;
                entry->numa_node_id = node;
                entry->port_count = 0;
            }
        }

        /* Step 3b : Each port is assigned to exactly one CPU. A node's ports
           are split into contiguous blocks over that node's CPUs, as evenly
           as possible : with P ports and C CPUs, the first (P % C) CPUs get
           (P / C + 1) ports and the rest get (P / C).
           e.g. 4 ports, CPUs 1,2,3  =>  CPU1 : 0,1   CPU2 : 2   CPU3 : 3 */
        for (uint8_t node = 0; node < numa_node_count; node++) {

            uint8_t n_ports = numa_port_count[node];
            if (!n_ports) continue;

            /* Entries of this node are contiguous in map[] (Step 3a) */
            uint16_t first = 0, n_cpus = 0;
            for (uint16_t e = 0; e < map_count; e++) {
                if (map[e].numa_node_id != node) continue;
                if (!n_cpus) first = e;
                n_cpus++;
            }

            if (n_cpus) {

                uint8_t base = n_ports / n_cpus;
                uint8_t rem  = n_ports % n_cpus;
                uint8_t p    = 0;

                for (uint16_t k = 0; k < n_cpus && p < n_ports; k++) {

                    cpu_port_map_t *entry = &map[first + k];
                    uint8_t n = base + (k < rem ? 1 : 0);

                    while (n--) {
                        entry->port_ids[entry->port_count++] = numa_ports[node][p++];
                    }
                }
                continue;
            }

            /* No eligible CPU on this node (e.g. a CPU-less node) : these
               ports still need a poller, so give each one to the least
               loaded CPU on any other node */
            for (uint8_t p = 0; p < n_ports; p++) {

                cpu_port_map_t *least = NULL;

                for (uint16_t e = 0; e < map_count; e++) {
                    if (map[e].port_count >= MAX_PORTS_PER_CPU) continue;
                    if (!least || map[e].port_count < least->port_count) {
                        least = &map[e];
                    }
                }

                if (!least) {
                    cprintf ("\nError : No CPU available to poll port %u\n",
                             numa_ports[node][p]);
                    continue;
                }

                least->port_ids[least->port_count++] = numa_ports[node][p];
            }
        }

        /* Step 3c : Drop CPUs which got no port (more CPUs than ports) */
        uint16_t used = 0;

        for (uint16_t e = 0; e < map_count; e++) {
            if (!map[e].port_count) continue;
            if (used != e) map[used] = map[e];
            used++;
        }

        map_count = used;

        if (!map_count) {
            free (map);
            map = NULL;
            goto done;
        }

        *map_count_out = map_count;
    }

done:
    free (numa_ports);
    free (numa_port_count);
    free (numa_cpus);
    free (numa_cpu_count);

    /* Step 5 : Caller must free */
    return map;
}


/* Transmit the pkt out of dp_intf, through the TX worker if it has one.
 *
 * The caller keeps its own mbuf reference, whatever the outcome : this function
 * takes one reference for the transmission, and releases it if the pkt is
 * dropped. The RX worker thread frees the pkt after datapath processing. */
static int 
dpdk_send_xmit_out(dp_intf_t *dp_intf, struct rte_mbuf *mbuf) {

    int rc = 0;

    /* The reference of this transmission. Must be taken before the pkt is
       visible to the TX worker or the driver, as they release it */
    rte_mbuf_refcnt_update(mbuf, 1);

    if (dp_intf->tx_worker_q) {

        /* Queue the packet into worker Queue so that it gets transmitted within 
            same numa node */
        if (ll_pkt_q_enqueue (
                 ll_pkt_q_get_ev_dis(dp_intf->tx_worker_q), 
                 dp_intf->tx_worker_q, 
                 (char *)mbuf, 
                 dp_intf->port_id)) {

            return 0;
        }

        /* Queue is FULL, drop the pkt : release the reference taken above */
        rte_pktmbuf_free(mbuf);
        return -1;
    }

    /* Atomically claim a ticket from a free-running counter, then derive
       the queue locally. Every thread gets its own private qid, which is
       used for lock, tx and unlock alike. The counter is never wrapped
       explicitly; uint32 overflow is well-defined and harmless here. */
    uint16_t qid = (uint16_t)(__atomic_fetch_add(&dp_intf->tx_q_selector,
                                1, __ATOMIC_RELAXED) % dp_intf->dpdk_max_tx_queues);

    rte_spinlock_lock(dp_intf->tx_q_spinlock[qid]);

    rc = rte_eth_tx_burst(dp_intf->port_id, qid, &mbuf, 1);

    if (unlikely(rc == 0)) {
        rte_pktmbuf_free(mbuf);
    }
    rte_spinlock_unlock(dp_intf->tx_q_spinlock[qid]);

    return rc;
}

/* Called by the TX worker only. Uses up one mbuf reference : the driver releases
 * it if it accepts the pkt, else it is released here. */
static int 
dpdk_send_xmit_out_no_lock(dp_intf_t *dp_intf, struct rte_mbuf *mbuf) {

    int rc = 0;
    uint16_t qid = dp_intf->tx_q_selector;

    rc = rte_eth_tx_burst(dp_intf->port_id, qid, &mbuf, 1);
    if (unlikely(rc == 0)) {
        rte_pktmbuf_free(mbuf);
    }    
    dp_intf->tx_q_selector++;
    dp_intf->tx_q_selector = dp_intf->tx_q_selector % dp_intf->dpdk_max_tx_queues;
    return rc;
}

/* Flood the pkt out of all physical interfaces except 'port_id'.
 *
 * The mbuf is not copied : the same buffer is sent on every egress port, so
 * it must not be modified from here on.
 *
 * The caller keeps, and later frees, its own mbuf reference.
 * dpdk_send_xmit_out takes one more for each egress port. */
static void
dp_pkt_hub_xmit_flood (struct rte_mbuf *mbuf, uint16_t port_id) {

    for (uint16_t i = 0; i < DP_MAX_INTF; i++) {

        if (i == port_id) continue;

        /* Plain load : intf_table[] does not change once the RX/TX threads run */
        dp_intf_t *dp_intf = dp_ctx.intf_table[i];
        if (!dp_intf) continue;
        if (dp_intf->if_type != DP_INTF_TYPE_PHY) continue;

        dpdk_send_xmit_out (dp_intf, mbuf);
    }
}

/* Datapath processing of one pkt. Must not free the mbuf : the RX worker thread
 * does it when this function returns. Code which needs the mbuf for longer
 * (e.g. to hand it over to another thread) must take its own reference. */
static void 
dp_pkt_entry_point (struct rte_mbuf *mbuf) {

    /* Implement Data path Pipeline here */

    /* Get the port ID from the mbuf, get dp_intf_t from the port id.
       mbuf->port is the DPDK port the packet arrived on, which is also
       the index into dp_ctx.intf_table (see DPDK_ConfigureInterfaces) */
    uint16_t port_id = mbuf->port;

    if (port_id >= DP_MAX_INTF) return;

    dp_intf_t *dp_intf = dp_ctx.intf_table[port_id];
    if (!dp_intf) return;

    /* print the packet recvd on this interface */
    uint32_t pkt_len = rte_pktmbuf_pkt_len(mbuf);

    if (rte_pktmbuf_data_len(mbuf) < sizeof (struct rte_ether_hdr)) {
        cprintf ("Error : %s : Invalid pkt len = %u recvd, pkt ignored\n", dp_intf->if_name, pkt_len);
        return;
    }

    struct rte_ether_hdr *eth = rte_pktmbuf_mtod(mbuf, struct rte_ether_hdr *);

    char src_mac[RTE_ETHER_ADDR_FMT_SIZE];
    char dst_mac[RTE_ETHER_ADDR_FMT_SIZE];
    rte_ether_format_addr (src_mac, sizeof (src_mac), &eth->src_addr);
    rte_ether_format_addr (dst_mac, sizeof (dst_mac), &eth->dst_addr);

    /* One cprintf per packet, so lines from different worker cores
       do not interleave mid-line */
    cprintf ("%s (port %u) : Rx pkt len = %u, %s -> %s, ethertype = 0x%04x\n",
             dp_intf->if_name, port_id, pkt_len, src_mac, dst_mac,
             rte_be_to_cpu_16(eth->ether_type));

    refresh();

    dp_pkt_hub_xmit_flood (mbuf, port_id);
}


/*
 * Worker thread : one per core, pinned to cpu_port_map_t::cpu_id.
 * Polls all ports assigned to this core. The argument is this core's
 * entry in the CPU-port map, which stays alive for the thread's lifetime.
 */
static void *
dpdk_dp_pkt_entry_thread_function (void *arg) {

    int i;
    uint16_t nb_rx;
    struct rte_mbuf *mbuf;
    struct rte_mbuf *bufs[DP_RX_BURST_SIZE];
    cpu_port_map_t *cpu_port_map = (cpu_port_map_t *)arg;

    while (1) {

        for (uint16_t p = 0; p < cpu_port_map->port_count; p++) {

            dp_intf_t *dp_intf = dp_ctx.intf_table[cpu_port_map->port_ids[p]];
            if (!dp_intf) continue;

            uint16_t dpdk_port_id = (uint16_t)dp_intf->port_id;

            for (uint16_t q_id = 0; q_id < dp_intf->dpdk_max_rx_queues; q_id++) {

                nb_rx = rte_eth_rx_burst (dpdk_port_id, q_id, bufs, DP_RX_BURST_SIZE);

                /* No packet in this Queue, check next */
                if (nb_rx == 0) continue;
         
                /* Now process the Burst of packets */
                for (i = 0; i < nb_rx; i++) {
                    
                    mbuf = bufs[i];
                    dp_pkt_entry_point (mbuf);

                    /* Datapath is done with the pkt : release the reference
                       given by rte_eth_rx_burst */
                    rte_pktmbuf_free(mbuf);
                }
            }
        }
    }

    return NULL;
}

/*
 * Consolidated report : which cores of each NUMA node run the CP/DP mgmt,
 * RX and TX threads. Only threads which were actually launched are shown, so
 * an RX eligible core that got no port to poll is not listed.
 */
static void
dp_print_thread_placement_report (const cpu_port_map_t *rx_map,
                                  uint16_t rx_map_count,
                                  const cpu_tx_port_map_t *tx_map,
                                  uint8_t tx_map_count) {

    uint8_t numa_node_count = system_get_max_numa_node_count();

    cprintf ("\nThread Placement Report :\n");
    cprintf ("%-6s%-18s%-24s%s\n", "NUMA", "CP/DP Mgmt Core", "RX Cores", "TX Core");

    for (uint8_t node = 0; node < numa_node_count; node++) {

        /* CP and DP event dispatchers are both pinned to core 0 */
        uint8_t cpus[MAX_CPUS_PER_NUMA];
        uint8_t cpu_count = system_get_cpus_per_numa_nodes(node, cpus);
        const char *mgmt = "-";

        for (uint8_t c = 0; c < cpu_count; c++) {
            if (cpus[c] == 0) mgmt = "0";
        }

        /* Max 5 chars per CPU : "255, " */
        char rx[MAX_CPUS_PER_NUMA * 5 + 1] = "-";
        size_t len = 0;

        for (uint16_t i = 0; i < rx_map_count; i++) {

            if (!rx_map[i].running || rx_map[i].numa_node_id != node) continue;
            if (len >= sizeof (rx)) break;

            len += snprintf (rx + len, sizeof (rx) - len, "%s%u",
                             len ? ", " : "", rx_map[i].cpu_id);
        }

        char tx[32] = "- (Run to Completion)";

        if (tx_map && node < tx_map_count && tx_map[node].cpu_id) {
            snprintf (tx, sizeof (tx), "%u", tx_map[node].cpu_id);
        }

        cprintf ("%-6u%-18s%-24s%s\n", node, mgmt, rx, tx);
    }

    cprintf ("\n");
}

/* tx_map : return value of DPDK_run_TX_Worker_Threads. RX workers are never
   placed on a core present in it. May be NULL (no TX workers) */
void 
DPDK_PollInterfaces(dp_ctx_t *dp_ctx,
                    const cpu_tx_port_map_t *tx_map,
                    uint8_t tx_map_count) {

    uint16_t map_count = 0;
    cpu_port_map_t *map = Linux_dpdk_build_cpu_port_map(dp_ctx, tx_map,
                                                        tx_map_count, &map_count);

    if (!map || map_count == 0) {

        cprintf ("\nError : No CPU <--> Port Mapping found\n");
        dp_print_thread_placement_report (NULL, 0, tx_map, tx_map_count);
        return;
    }

    /* print the CPU port mapping */
    cprintf ("CPU -> Port Mapping (%u CPUs) :\n", map_count);

    for (uint16_t i = 0; i < map_count; i++) {

        cpu_port_map_t *entry = &map[i];

        cprintf("NUMA %u : CPU %u  ->  port IDs: ",
               entry->numa_node_id, entry->cpu_id);

        for (uint8_t p = 0; p < entry->port_count; p++) {
            cprintf("%u%s", entry->port_ids[p],
                   (p + 1 < entry->port_count) ? ", " : "");
        }
        cprintf("\n");
    }

    /* Launching Worker Threads */
    char thread_name[32];
    cpu_set_t cpu_set;
    pthread_attr_t thread_attr;

    pthread_attr_init(&thread_attr);
    pthread_attr_setdetachstate(&thread_attr, PTHREAD_CREATE_DETACHED);

    for (uint16_t i = 0; i < map_count; i++) {

        cpu_port_map_t *entry = &map[i];

        /* Pin the worker thread to the core */
        CPU_ZERO(&cpu_set);
        CPU_SET(entry->cpu_id, &cpu_set);

        /* We will going to pin the thread to this dedicated CPU.*/
        if (pthread_attr_setaffinity_np(&thread_attr, sizeof(cpu_set_t), &cpu_set)) {
            cprintf ("\nError : Failed to set affinity for CPU %u\n", entry->cpu_id);
            continue;
        }

        pthread_t dp_thread;

        if (pthread_create (&dp_thread, &thread_attr,
                            dpdk_dp_pkt_entry_thread_function, (void *)entry)) {
            cprintf ("\nError : Failed to launch worker thread on CPU %u\n", entry->cpu_id);
            continue;
        }

        /* Name the worker thread : DPDK-C-<cpu-id> (max 15 chars + NUL) */
        snprintf (thread_name, sizeof (thread_name), "DPDK-C-%u", entry->cpu_id);
        pthread_setname_np (dp_thread, thread_name);
        entry->running = true;

        cprintf ("Launched worker thread %s\n", thread_name);
    }

    pthread_attr_destroy(&thread_attr);

    dp_print_thread_placement_report (map, map_count, tx_map, tx_map_count);

    /* map[] is not freed : each worker thread references its own entry
       for the lifetime of the thread */
}

/*
 * Work Queue callback of the TX worker threads.
 *
 * One queue serves all ports of a NUMA node, and a flooded mbuf is shared by
 * several egress ports, so the egress port cannot be read from the mbuf.
 * Producers must therefore enqueue :
 *      pkt      = struct rte_mbuf *
 *      pkt_size = egress DPDK port id (not the pkt length)
 *
 * A successful enqueue hands one mbuf reference over to the TX worker.
 */
static void
dp_tx_worker_q_cbk (ll_event_dispatcher_t *ev_dis, void *arg, uint32_t size) {

    uint32_t port_id = size;
    struct rte_mbuf *mbuf = (struct rte_mbuf *)arg;

    if (!mbuf) return;
    
    dp_intf_t *dp_intf = port_id < DP_MAX_INTF ? dp_ctx.intf_table[port_id] : NULL;

    /* No such port : release the reference handed over with the pkt */
    if (!dp_intf) {
        rte_pktmbuf_free(mbuf);
        return;
    }

    /* Uses up the reference handed over, whether the pkt is sent or dropped */
    dpdk_send_xmit_out_no_lock (dp_intf, mbuf);
}


/* 
Conventions : 
NUMA node are designated as NUMA1, NUMA2, NUMA3, ... etc..
Cores are designated as CXY, where X represent NUMA id, and Y represent Core id (starting from 0 for each NUMA node)

Goal : Choose a dedicated core to run TX thread ( LockLessEvDis thread in POLL mode) for each NUMA node. 
This is to ensure that TX thread runs on the same NUMA node as the physical ports present on that NUMA node. 
TX thread would have responsibility to transmit the packets out of the physical ports present on the local NUMA node.

Rules : 

System Configuration	          CP/DP Mgmt Thread	   RX Thread	                 TX Thread
NUMA1 – 1 Core (C0)	                 C10	           C10	                      Do not run (Run to Completion)
NUMA1 – 2 Cores (C0, C1)	         C10	           C11	                      Do not run (Run to Completion)
NUMA1 – 2+ Cores (C0, C1, C2...)	 C10	           C11, C12, …, C1(n-2)	      C1(n-1)
NUMA2 – 1 Core	                     –	               C20	                      Do not run (Run to Completion)
NUMA2 – 2 Cores	                     –	               C20	                      C21
NUMA2 – 2+ Cores	                 –	               C20, C21, …, C2(n-2)	      C2(n-1
Similarly repeat for NUMA3, NUMA4, … etc..

Consolidate the report which shows on which Numa node, What Cores are running : 
    1. CP/DP Mgmt Threads
    2. RX Threads
    3. TX Threads

    and Print it to convey the user.

Constraints : 
    1. TX thread should not run on the same core as RX thread or CP/DP Mgmt thread.
    2. TX thread should run on the same NUMA node as the physical ports present on that NUMA node.

Result : 
    Each Physical interface dp_intf_t::tx_worker_q is assigned to the TX worker thread of the same NUMA node as the physical port.

Test : 
    So, run the core / RT / TX allocation as a test case and verify that allocation are as per rules. Check boundary conditions by assuming different number of cores on each NUMA node and verify that allocation is as per rules.
*/

cpu_tx_port_map_t *
DPDK_run_TX_Worker_Threads(dp_ctx_t *dp_ctx, uint8_t *count) {

    *count = 0;

    uint8_t numa_node_count = system_get_max_numa_node_count();

    /* One entry per NUMA node. Zeroed, so cpu_id = 0 (no core selected)
       unless a TX worker is successfully created for the node below */
    cpu_tx_port_map_t *map =
        (cpu_tx_port_map_t *) calloc (numa_node_count, sizeof (cpu_tx_port_map_t));

    if (!map) {
        cprintf ("\nError : TX worker map allocation failed\n");
        return NULL;
    }

    for (uint8_t node = 0; node < numa_node_count; node++) {

        cpu_tx_port_map_t *entry = &map[node];
        entry->numa_node_id = node;

        uint8_t cpus[MAX_CPUS_PER_NUMA];
        uint8_t cpu_count = system_get_cpus_per_numa_nodes(node, cpus);

        /* Candidate is the highest numbered CPU of the node. The choice is
           recorded in map[], which DPDK_PollInterfaces consults to keep RX
           workers off this core */
        uint8_t tx_cpu = 0;
        bool has_core0 = false;

        for (uint8_t c = 0; c < cpu_count; c++) {
            if (cpus[c] == 0) has_core0 = true;
            if (cpus[c] > tx_cpu) tx_cpu = cpus[c];
        }

        /* The TX worker must leave at least one core of the node for RX.
           Core 0 is reserved for CP/DP mgmt threads and does not count, so
           the node having core 0 needs three cores, any other node needs
           two. This also guarantees that tx_cpu is never core 0. Nodes with
           fewer cores transmit from the RX thread (Run to Completion) */
        uint8_t min_cpus = has_core0 ? 3 : 2;

        if (cpu_count < min_cpus) {
            cprintf ("NUMA %u : %u CPU(s)%s, TX worker not launched (needs %u), Run to Completion\n",
                     node, cpu_count, has_core0 ? " including core 0" : "", min_cpus);
            continue;
        }

        /* TX worker thread, pinned to the chosen core */
        char ev_dis_name[32];
        snprintf (ev_dis_name, sizeof (ev_dis_name), "DP_TX_EV_DIS_%u", node);

        ll_event_dispatcher_t *ev_dis = ll_event_dispatcher_create(ev_dis_name, tx_cpu);

        if (!ev_dis) {
            cprintf ("\nError : NUMA %u : Failed to create TX worker on CPU %u\n",
                     node, tx_cpu);
            continue;
        }

        /* Work Queue. No free_fn : dp_tx_worker_q_cbk hands the
           mbufs to the driver, the dispatcher must not free them again */
        ll_pkt_q_t *tx_worker_q = ll_pkt_q_create(ev_dis,
                                        dp_tx_worker_q_cbk,
                                        LL_TASK_PRIORITY_CRITICAL,
                                        NULL);

        if (!tx_worker_q) {
            cprintf ("\nError : NUMA %u : Failed to create TX worker queue\n", node);
            ll_event_dispatcher_destroy(ev_dis);
            continue;
        }

        /* Assign the Work Queue to all physical ports of this node */
        for (int i = 0; i < DP_MAX_INTF; i++) {

            dp_intf_t *dp_intf = dp_ctx->intf_table[i];
            if (!dp_intf) continue;
            if (dp_intf->if_type != DP_INTF_TYPE_PHY) continue;

            uint8_t port_node = system_port_get_numa_node(dp_intf->port_id);

            /* Defensive : DPDK reported a node sysfs does not know about */
            if (port_node >= numa_node_count) port_node = 0;
            if (port_node != node) continue;

            dp_intf->tx_worker_q = tx_worker_q;
        }

        /* Start the TX worker thread */
        ll_event_dispatcher_run(ev_dis, LL_EV_DIS_MODE_POLL);

        entry->cpu_id = tx_cpu;
        cprintf ("NUMA %u : Launched TX worker %s on CPU %u\n",
                 node, ev_dis_name, tx_cpu);
    }

    /* Caller must free */
    *count = numa_node_count;
    return map;
}
