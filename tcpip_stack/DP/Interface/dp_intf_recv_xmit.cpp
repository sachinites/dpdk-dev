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
#include "../dp_ctx.h"
#include "dp_intf.h"

#define MAX_PORTS_PER_CPU 16
#define DP_RX_BURST_SIZE  32

extern dp_ctx_t dp_ctx;
extern int cprintf (const char *format, ...);

typedef struct cpu_port_map_ {

    uint8_t cpu_id;
    uint8_t numa_node_id;
    uint16_t port_ids[MAX_PORTS_PER_CPU];
    uint16_t port_count;

} cpu_port_map_t;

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
 *   4. Exclude core 0 (reserved for control plane) from port assignment.
 *      On a single-core machine there is no choice : all physical ports,
 *      irrespective of their NUMA node, are mapped to that single core.
 *   5. Return the resulting cpu_port_map_t array (caller must free it).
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
Linux_dpdk_build_cpu_port_map(dp_ctx_t *dp_ctx, uint16_t *map_count_out) {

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

            for (uint8_t c = 0; c < numa_cpu_count[node]; c++) {

                uint8_t cpu_id = numa_cpus[node][c];

                /* Step 4 : Exclude core 0, reserved for control plane */
                if (cpu_id == 0) continue;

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

            /* No eligible CPU on this node (e.g. it only has core 0) : these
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

/*
 * TX queue selection.
 *
 * A DPDK TX queue must not be used by two threads at once. Each worker
 * transmits on queue (cpu_id % nb_txq) of the egress port, so workers on
 * different CPUs normally use different queues. When a port has fewer TX
 * queues than there are workers (common for virtio / VM NICs with 1 queue),
 * several workers land on the same queue, so every TX queue is guarded by
 * a spinlock. Uncontended, the lock costs one atomic per burst.
 */
#define DP_MAX_TX_LOCKED_QUEUES 16

static rte_spinlock_t dp_tx_q_lock[DP_MAX_INTF][DP_MAX_TX_LOCKED_QUEUES];

static uint16_t
dpdk_send_xmit_out (dp_intf_t *dp_intf, struct rte_mbuf **pkts, uint16_t nb_pkts) {

    uint16_t nb_txq = dp_intf->dpdk_max_tx_queues;
    if (!nb_txq) return 0;

    if (nb_txq > DP_MAX_TX_LOCKED_QUEUES) nb_txq = DP_MAX_TX_LOCKED_QUEUES;

    uint16_t port_id = (uint16_t)dp_intf->port_id;
    uint16_t q_id = 0;
    rte_spinlock_t *lock = &dp_tx_q_lock[port_id][q_id];

    rte_spinlock_lock (lock);
    uint16_t nb_tx = rte_eth_tx_burst (port_id, q_id, pkts, nb_pkts);
    rte_spinlock_unlock (lock);

    return nb_tx;
}

/* Flood the pkt out of all physical interfaces except 'port_id'.
 *
 * The mbuf is not copied : the same buffer is sent on every egress port,
 * with its reference count raised once per transmission. The driver frees
 * (drops one reference) after it has sent the pkt, and the caller still
 * owns, and frees, its original reference. The pkt must therefore not be
 * modified from here on. */
static void
dp_pkt_hard_xmit_flood (struct rte_mbuf *mbuf, uint16_t port_id) {

    for (uint16_t i = 0; i < DP_MAX_INTF; i++) {

        if (i == port_id) continue;

        dp_intf_t *dp_intf = dp_ctx.intf_table[i];
        if (!dp_intf) continue;
        if (dp_intf->if_type != DP_INTF_TYPE_PHY) continue;

        /* One reference for the driver, released once the pkt is sent */
        rte_pktmbuf_refcnt_update (mbuf, 1);

        if (dpdk_send_xmit_out (dp_intf, &mbuf, 1) == 0) {

            /* TX ring full : pkt not queued, take the driver's reference back */
            rte_pktmbuf_free (mbuf);
        }
    }
}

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

    dp_pkt_hard_xmit_flood (mbuf, port_id);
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
                    rte_pktmbuf_free(mbuf);
                }
            }
        }
    }

    return NULL;
}

void 
DPDK_PollInterfaces(dp_ctx_t *dp_ctx) {

    uint16_t map_count = 0;
    cpu_port_map_t *map = Linux_dpdk_build_cpu_port_map(dp_ctx, &map_count);

    if (!map || map_count == 0) {

        cprintf ("\nError : No CPU <--> Port Mapping found\n");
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

        cprintf ("Launched worker thread %s\n", thread_name);
    }

    pthread_attr_destroy(&thread_attr);

    /* map[] is not freed : each worker thread references its own entry
       for the lifetime of the thread */
}
