#include <stdint.h>
#include <stdlib.h>
#include <memory.h>
#include "../../libs/Numa/Numa.h"
#include "../dp_ctx.h"
#include "dp_intf.h"

#define MAX_PORTS_PER_CPU 16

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
 *   3. Prepare the cpu_port_map_t object.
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

        /* Step 3 : Every eligible CPU gets all ports local to its NUMA node */
        uint16_t map_count = 0;

        for (uint8_t node = 0; node < numa_node_count; node++) {

            if (!numa_port_count[node]) continue;

            for (uint8_t c = 0; c < numa_cpu_count[node]; c++) {

                uint8_t cpu_id = numa_cpus[node][c];

                /* Step 4 : Exclude core 0, reserved for control plane */
                if (cpu_id == 0) continue;

                cpu_port_map_t *entry = &map[map_count++];
                entry->cpu_id = cpu_id;
                entry->numa_node_id = node;
                entry->port_count = numa_port_count[node];
                memcpy (entry->port_ids, numa_ports[node],
                        numa_port_count[node] * sizeof (uint16_t));
            }
        }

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

        cprintf ("  CPU %-3u (NUMA %u) : %u port(s) :",
            entry->cpu_id, entry->numa_node_id, entry->port_count);

        for (uint16_t p = 0; p < entry->port_count; p++) {

            cprintf (" %s(%u)", dp_ctx->intf_table[p]->if_name, entry->port_ids[p]);
        }
        cprintf ("\n");
    }
}