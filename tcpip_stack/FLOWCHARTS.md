# tcpip_stack flowcharts

How the stack starts up, and what happens to a packet from RX to TX.
The diagrams are Mermaid. They render on GitHub and in the VS Code Markdown preview.

1. [NIC initialisation](#1-nic-initialisation)
2. [CP/DP initialisation](#2-cpdp-initialisation)
3. [RX/TX thread initialisation](#3-rxtx-thread-initialisation)
4. [RX/TX thread core allocation](#4-rxtx-thread-core-allocation)
5. [RX to TX thread handover](#5-rx-to-tx-thread-handover)
6. [Run to completion](#6-run-to-completion)
7. [Reference count handling](#7-reference-count-handling)
8. [Flooding the packet](#8-flooding-the-packet)

Colours show which thread runs a step:

```mermaid
flowchart LR
    A["Main thread"]:::main
    B["CP or DP mgmt thread<br/>(core 0)"]:::mgmt
    C["RX worker thread"]:::rx
    D["TX worker thread"]:::tx
    E["NIC / PMD driver"]:::nic
    F["Packet dropped"]:::drop

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
    classDef mgmt fill:#ede9fe,stroke:#6d28d9,color:#2e1065
    classDef rx fill:#dbeafe,stroke:#1d4ed8,color:#172554
    classDef tx fill:#dcfce7,stroke:#15803d,color:#052e16
    classDef nic fill:#fef3c7,stroke:#b45309,color:#451a03
    classDef drop fill:#fee2e2,stroke:#b91c1c,color:#450a0a
```

## Overview: startup order

Everything below is called from [`main()`](main.cpp#L26), in this order.

```mermaid
flowchart TD
    A["rte_eal_init()"]:::main --> B["libcli_init(), nw_init_cli()<br/>build the CLI tree"]:::main
    B --> C["init_dp_ctx()<br/>DP mgmt thread + mbuf pools"]:::main
    C --> D["init_cp_ctx()<br/>CP mgmt thread"]:::main
    D --> E["sleep 1 s<br/>let the DP mgmt thread start"]:::main
    E --> F["DPDK_LoadInterfaces()<br/>discover NICs, create CP and DP interfaces"]:::main
    F --> G["wait about 2 s<br/>let the DP mgmt thread fill intf_table"]:::main
    G --> H["DPDK_ConfigureInterfaces()<br/>queues, rings, start ports"]:::main
    H --> I["DPDK_run_TX_Worker_Threads()<br/>returns tx_map: TX core of each NUMA node"]:::main
    I --> J["DPDK_PollInterfaces(tx_map)<br/>start RX workers on the remaining cores"]:::main
    J --> K["cli_start_shell()<br/>main thread becomes the CLI"]:::main

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
```

Two orderings matter:

- **DP before CP**, because the CP may send entries to the DP while it initialises.
- **TX workers before RX workers**, because RX placement has to avoid the TX cores.

## 1. NIC initialisation

### 1a. Discovery: from PCI device to `intf_table[]`

```mermaid
flowchart TD
    A["dpdk_bind_nics.sh<br/>bind NICs to uio_pci_generic"]:::nic --> B["rte_eal_init()<br/>probes NICs, assigns port_id 0..n-1"]:::main
    B --> C["DPDK_LoadInterfaces()"]:::main
    C --> D{"More ports?"}:::main
    D -- no --> Z["Done"]:::main
    D -- yes --> E["Read dev_info, MAC, PCI name, NUMA node<br/>Name the port eth + port_id"]:::main
    E --> F["NICCreate()<br/>new PhysicalInterface, ifindex = port_id<br/>add to intf_by_name and intf_by_ifindex"]:::main
    F --> G["cp2dp_interface_create()<br/>build dp_msg: INTF_TABLE, DP_CREATE"]:::main
    G --> H["cp2dp_submit()<br/>enqueue on dp_ctx.cp2dp_wq"]:::main
    H --> D
    H -. "asynchronous" .-> I["cp2dp_wq_cbk()<br/>cp2dp_process_dp_msg()"]:::mgmt
    I --> J["dp_create_interface()<br/>allocate dp_intf_t on the NIC's NUMA node"]:::mgmt
    J --> K["dp_ctx.intf_table[port_id] = intf"]:::mgmt
    K --> L["free(dp_msg)"]:::mgmt

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
    classDef mgmt fill:#ede9fe,stroke:#6d28d9,color:#2e1065
    classDef nic fill:#fef3c7,stroke:#b45309,color:#451a03
```

`port_id` is the same number everywhere: DPDK port, CP `ifindex`, and index into `intf_table[]`.

### 1b. Port configuration

`DPDK_ConfigureInterfaces()` calls `dpdk_port_configure()` for each physical interface in `intf_table[]`.

```mermaid
flowchart TD
    A["For each DP_INTF_TYPE_PHY interface<br/>pick mbuf_pools[NUMA node of the port]"]:::main
    A --> B["rte_eth_dev_info_get()<br/>read max RX and TX queues"]:::main
    B --> C["rte_eth_dev_configure()<br/>request the maximum number of queues"]:::main
    C --> D["rte_eth_dev_adjust_nb_rx_tx_desc()<br/>fit ring size 1024 to what the NIC supports"]:::main
    D --> E["rte_eth_rx_queue_setup() for each RX queue<br/>attach the NUMA-local mbuf pool"]:::main
    E --> F["rte_eth_tx_queue_setup() for each TX queue"]:::main
    F --> G["dp_init_tx_q_spinlocks()<br/>one spinlock for each TX queue"]:::main
    G --> H["rte_eth_dev_start()"]:::main
    H --> I["rte_eth_promiscuous_enable()"]:::main
    I --> J["Port is live"]:::nic

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
    classDef nic fill:#fef3c7,stroke:#b45309,color:#451a03
```

Any DPDK call that returns an error in `dpdk_port_configure()` after `rte_eth_dev_info_get()` stops the program through `assert`.

Source: [LinuxInterface.cpp](CP/LinuxInterface.cpp#L33), [cp2dp.cpp](dpal/cp2dp.cpp#L32), [dp_prog_api.cpp](DP/dp-program/dp_prog_api.cpp#L17), [dp_ctx.cpp](DP/dp_ctx.cpp#L174)

## 2. CP/DP initialisation

The CP and the DP each get one event dispatcher thread. Both are pinned to core 0 and sleep until work is queued (`LL_EV_DIS_MODE_EVENT`).

```mermaid
flowchart TD
    subgraph DP["init_dp_ctx()"]
        direction TB
        D1["ll_event_dispatcher_create<br/>DP_EV_DIS, core 0"]:::main
        D2["Create cp2dp_wq<br/>callback cp2dp_wq_cbk, CRITICAL"]:::main
        D3["Create show_cli_wq<br/>callback cli_wq_cbk, CRITICAL"]:::main
        D4["ll_event_dispatcher_run(EVENT)<br/>thread starts"]:::main
        D5["Create one mbuf pool for each NUMA node<br/>named MP_DP_node"]:::main
        D1 --> D2 --> D3 --> D4 --> D5
    end

    subgraph CP["init_cp_ctx()"]
        direction TB
        C1["Create intf_by_name and<br/>intf_by_ifindex maps"]:::main
        C2["ll_event_dispatcher_create<br/>CP_EV_DIS, core 0"]:::main
        C3["Create show_cli_wq<br/>callback cli_wq_cbk, CRITICAL"]:::main
        C4["Create config_cli_wq<br/>callback cli_wq_cbk, LOW"]:::main
        C5["ll_event_dispatcher_run(EVENT)<br/>thread starts"]:::main
        C6["bitmap_init(if_index_bm)"]:::main
        C1 --> C2 --> C3 --> C4 --> C5 --> C6
    end

    D5 --> C1

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
```

Once both threads run, work reaches them only through these queues:

```mermaid
flowchart LR
    CLI["CLI<br/>(main thread)"]:::main
    LOAD["Interface create / delete"]:::main

    CLI -- "CP show, caller waits" --> Q1[("CP show_cli_wq")]
    CLI -- "CP config, caller does not wait" --> Q2[("CP config_cli_wq")]
    CLI -- "DP show, caller waits" --> Q3[("DP show_cli_wq")]
    LOAD -- "cp2dp_submit()" --> Q4[("DP cp2dp_wq")]

    Q1 --> CPT["CP_EV_DIS thread"]:::mgmt
    Q2 --> CPT
    Q3 --> DPT["DP_EV_DIS thread"]:::mgmt
    Q4 --> DPT
    DPT --> T["dp_ctx.intf_table[]"]

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
    classDef mgmt fill:#ede9fe,stroke:#6d28d9,color:#2e1065
```

**mbuf pool size** for a node = (RX queues × 1024) + (TX queues × 1024), summed over its ports, + 8192 spare.

Source: [dp_ctx.cpp](DP/dp_ctx.cpp#L101), [cp_ctx.cpp](CP/cp_ctx.cpp#L11), [cli_thread_handoff.cpp](cli_thread_handoff.cpp#L75)

## 3. RX/TX thread initialisation

### 3a. TX workers: at most one for each NUMA node

A TX worker is an event dispatcher in poll mode, with one work queue shared by all physical ports of its node.

```mermaid
flowchart TD
    A["DPDK_run_TX_Worker_Threads()<br/>allocate map[], one entry for each node, cpu_id = 0"]:::main
    A --> B{"More NUMA nodes?"}:::main
    B -- no --> Z["Return map[] to main()"]:::main
    B -- yes --> C{"Enough cores for<br/>a TX worker?<br/>(section 4a)"}:::main
    C -- no --> R["No TX worker, tx_worker_q stays NULL<br/>ports of this node use run to completion"]:::main
    R --> B
    C -- yes --> D["ll_event_dispatcher_create<br/>DP_TX_EV_DIS_node, tx_cpu"]:::main
    D --> E["ll_pkt_q_create<br/>callback dp_tx_worker_q_cbk, 500 entries"]:::main
    E --> F["Set tx_worker_q on every<br/>physical port of this node"]:::main
    F --> G["ll_event_dispatcher_run(POLL)<br/>thread starts, pinned to tx_cpu"]:::main
    G --> H["map[node].cpu_id = tx_cpu"]:::main
    H --> B
    G -. "new thread" .-> T["Poll for queued packets forever"]:::tx

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
    classDef tx fill:#dcfce7,stroke:#15803d,color:#052e16
```

If the dispatcher or its queue cannot be created, the node also falls back to run to completion.

### 3b. RX workers: one for each core that has ports

```mermaid
flowchart TD
    A["DPDK_PollInterfaces(tx_map)"]:::main
    A --> B["Linux_dpdk_build_cpu_port_map()<br/>which core polls which ports (section 4b)"]:::main
    B --> C{"Map is empty?"}:::main
    C -- yes --> X["Print error and placement report<br/>no RX workers"]:::drop
    C -- no --> D{"More map entries?"}:::main
    D -- yes --> E["Set CPU affinity to entry.cpu_id"]:::main
    E --> F["pthread_create (detached)<br/>argument = this map entry"]:::main
    F --> G["Name it DPDK-C-cpu_id<br/>entry.running = true"]:::main
    G --> D
    D -- no --> H["Print thread placement report"]:::main
    F -. "new thread" .-> T["dpdk_dp_pkt_entry_thread_function()<br/>poll its ports forever"]:::rx

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
    classDef rx fill:#dbeafe,stroke:#1d4ed8,color:#172554
    classDef drop fill:#fee2e2,stroke:#b91c1c,color:#450a0a
```

The CPU-to-port map is never freed, because each RX worker keeps using its own entry. `tx_map` is freed by `main()` once placement is done.

Source: [TX workers](DP/Interface/dp_intf_recv_xmit.cpp#L675), [RX workers](DP/Interface/dp_intf_recv_xmit.cpp#L526), [dispatcher start](libs/EventDispatcher/LockLessEvDis.cpp#L551)

## 4. RX/TX thread core allocation

### 4a. Choosing the TX core of a node

```mermaid
flowchart TD
    A["Read the node's CPUs from sysfs"]:::main --> B["Candidate tx_cpu =<br/>highest numbered CPU of the node"]:::main
    B --> C{"Node contains core 0?"}:::main
    C -- "yes: core 0 is for mgmt" --> D{"3 or more CPUs?"}:::main
    C -- no --> E{"2 or more CPUs?"}:::main
    D -- yes --> T["TX worker on tx_cpu"]:::tx
    E -- yes --> T
    D -- no --> R["No TX worker<br/>run to completion"]:::rx
    E -- no --> R

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
    classDef rx fill:#dbeafe,stroke:#1d4ed8,color:#172554
    classDef tx fill:#dcfce7,stroke:#15803d,color:#052e16
```

### 4b. Assigning ports to RX cores

```mermaid
flowchart TD
    A["Group physical ports by NUMA node"]:::main --> B{"Any physical ports?"}:::main
    B -- no --> N["Return NULL"]:::drop
    B -- yes --> C["Read and sort the CPUs of each node"]:::main
    C --> D{"Only one CPU<br/>in the machine?"}:::main
    D -- yes --> S["That CPU polls every port"]:::rx
    D -- no --> E["For each CPU of each node"]:::main
    E --> F{"Core 0, and the node<br/>has other CPUs?"}:::main
    F -- yes --> SK["Skip: reserved for mgmt"]:::main
    F -- no --> G{"Is it the node's<br/>TX core?"}:::main
    G -- yes --> SK2["Skip: reserved for TX"]:::main
    G -- no --> H["CPU can run an RX worker"]:::main
    SK --> I
    SK2 --> I
    H --> I{"All CPUs checked:<br/>does the port's node have<br/>an RX CPU?"}:::main
    I -- yes --> J["Spread the node's ports evenly<br/>over its RX CPUs"]:::rx
    I -- no --> K["Give each port to the least<br/>loaded CPU on another node"]:::rx
    J --> L["Drop CPUs that got no port"]:::main
    K --> L
    L --> M["Return the CPU-to-port map"]:::main

    classDef main fill:#e5e7eb,stroke:#4b5563,color:#111827
    classDef rx fill:#dbeafe,stroke:#1d4ed8,color:#172554
    classDef drop fill:#fee2e2,stroke:#b91c1c,color:#450a0a
```

Each port is polled by exactly one core. Example: 4 ports on RX cores 1, 2 and 3 gives core 1 ports 0 and 1, core 2 port 2, core 3 port 3.

### Resulting placement

| Node | Cores in node | CP/DP mgmt | RX | TX |
|---|---|---|---|---|
| With core 0 | 1 (0) | 0 | 0 | none, run to completion |
| With core 0 | 2 (0, 1) | 0 | 1 | none, run to completion |
| With core 0 | n ≥ 3 (0 … n-1) | 0 | 1 … n-2 | n-1 |
| Without core 0 | 1 | – | that core | none, run to completion |
| Without core 0 | 2 or more | – | all except the highest | highest |

The RX column lists the cores that are allowed to run RX. A core that gets no port runs no RX worker.

Source: [Linux_dpdk_build_cpu_port_map()](DP/Interface/dp_intf_recv_xmit.cpp#L79), [TX core choice](DP/Interface/dp_intf_recv_xmit.cpp#L691), [Numa.cpp](libs/Numa/Numa.cpp#L43)

## 5. RX to TX thread handover

This path is used when the **egress** port has a `tx_worker_q`. Only the mbuf pointer and the egress port ID cross between threads. The packet data is not copied.

```mermaid
flowchart TD
    subgraph RX["RX worker thread: dpdk_send_xmit_out()"]
        direction TB
        R1["rte_mbuf_refcnt_update(mbuf, +1)"]:::rx
        R2["ll_pkt_q_enqueue(mbuf, egress port_id)"]:::rx
        R3{"Queue full?"}:::rx
        R4["rte_pktmbuf_free(mbuf)<br/>return -1"]:::drop
        R5{"Flip scheduled<br/>false to true?"}:::rx
        R6["Push tx_worker_q on the ready queue"]:::rx
        R7["return 0"]:::rx
        R1 --> R2 --> R3
        R3 -- yes --> R4
        R3 -- no --> R5
        R5 -- "yes: this thread won" --> R6 --> R7
        R5 -- "no: already scheduled" --> R7
    end

    Q[("tx_worker_q<br/>500 entries<br/>many producers, one consumer")]
    RQ[("ready queue")]

    subgraph TX["TX worker thread: ll_event_dispatcher_thread()"]
        direction TB
        T1{"Ready queue<br/>has work?"}:::tx
        T2["rte_pause()"]:::tx
        T3["Dequeue one packet"]:::tx
        T4["dp_tx_worker_q_cbk()<br/>intf_table[port_id]"]:::tx
        T5["dpdk_send_xmit_out_no_lock()<br/>rte_eth_tx_burst, 1 packet"]:::tx
        T6["scheduled = false"]:::tx
        T7{"tx_worker_q<br/>still has packets?"}:::tx
        T8["Schedule tx_worker_q again"]:::tx
        T1 -- no --> T2 --> T1
        T1 -- yes --> T3 --> T4 --> T5 --> T6 --> T7
        T7 -- yes --> T8 --> T1
        T7 -- no --> T1
    end

    R2 -.-> Q
    R6 -.-> RQ
    RQ -.-> T1
    Q -.-> T3
    T5 --> NIC["NIC sends the packet"]:::nic

    classDef rx fill:#dbeafe,stroke:#1d4ed8,color:#172554
    classDef tx fill:#dcfce7,stroke:#15803d,color:#052e16
    classDef nic fill:#fef3c7,stroke:#b45309,color:#451a03
    classDef drop fill:#fee2e2,stroke:#b91c1c,color:#450a0a
```

- **Why the egress port is queued:** a flooded mbuf goes to several ports, so the mbuf itself cannot say which one. The port ID travels in the queue's `pkt_size` field.
- **Why TX takes no spinlock:** every thread that sends to this port goes through `tx_worker_q`, so the TX worker is the only thread touching its TX queues.
- **Why `scheduled` exists:** it keeps `tx_worker_q` on the ready queue at most once, however many RX threads enqueue. The TX worker clears it and then checks the queue again, so a packet that arrives in between is not stranded.

Source: [dpdk_send_xmit_out()](DP/Interface/dp_intf_recv_xmit.cpp#L294), [dp_tx_worker_q_cbk()](DP/Interface/dp_intf_recv_xmit.cpp#L616), [ll_pkt_q_enqueue()](libs/EventDispatcher/LockLessEvDis.cpp#L811), [dispatcher loop](libs/EventDispatcher/LockLessEvDis.cpp#L401)

## 6. Run to completion

If the egress port has no `tx_worker_q`, the RX worker transmits the packet itself. One thread takes the packet from RX to TX.

```mermaid
flowchart TD
    A["rte_eth_rx_burst()<br/>up to 32 packets"]:::rx --> B["dp_pkt_entry_point(mbuf)"]:::rx
    B --> C["dp_pkt_hub_xmit_flood()<br/>for each egress port"]:::rx
    C --> D["dpdk_send_xmit_out()<br/>refcnt + 1"]:::rx
    D --> E{"Egress port has<br/>a tx_worker_q?"}:::rx
    E -- yes --> H["Hand over to the TX worker<br/>(section 5)"]:::tx
    E -- "no: run to completion" --> F["qid = tx_q_selector++ % max TX queues<br/>(atomic)"]:::rx
    F --> G["Lock tx_q_spinlock[qid]"]:::rx
    G --> I["rte_eth_tx_burst(port, qid, 1 packet)"]:::rx
    I --> J{"Accepted by the driver?"}:::rx
    J -- yes --> K["Driver now owns this reference"]:::nic
    J -- no --> L["rte_pktmbuf_free(mbuf)"]:::drop
    K --> M["Unlock tx_q_spinlock[qid]"]:::rx
    L --> M
    M --> N["Next egress port, then<br/>rte_pktmbuf_free() and next packet"]:::rx
    H --> N

    classDef rx fill:#dbeafe,stroke:#1d4ed8,color:#172554
    classDef tx fill:#dcfce7,stroke:#15803d,color:#052e16
    classDef nic fill:#fef3c7,stroke:#b45309,color:#451a03
    classDef drop fill:#fee2e2,stroke:#b91c1c,color:#450a0a
```

- **The choice is made for each egress port, not for each RX thread.** On a multi-NUMA machine, one flooded packet can go out directly on one port and through a TX worker on another.
- **Why the spinlock is needed here:** several RX workers can send to the same port at once, and a DPDK TX queue must not be used by two threads at the same time. Rotating `qid` spreads them over the queues, so they rarely wait for each other.

Source: [dpdk_send_xmit_out()](DP/Interface/dp_intf_recv_xmit.cpp#L320)

## 7. Reference count handling

The rule: **whoever holds a reference releases it exactly once.**

- The RX worker holds the reference it got from `rte_eth_rx_burst()` and releases it in its own loop. Datapath code never releases that one.
- Each transmission takes its own reference before the mbuf becomes visible to another thread or to the driver.

```mermaid
flowchart TD
    A["rte_eth_rx_burst()<br/>refcnt = 1, held by the RX worker"]:::rx --> B["dp_pkt_entry_point(mbuf)"]:::rx
    B --> C{"Packet valid, and there<br/>are egress ports?"}:::rx
    C -- no --> Z["RX worker loop:<br/>rte_pktmbuf_free(mbuf), refcnt - 1"]:::rx
    C -- "yes, for each egress port" --> D["rte_mbuf_refcnt_update(mbuf, +1)"]:::rx
    D --> E{"tx_worker_q?"}:::rx

    E -- yes --> F{"Enqueued?"}:::rx
    F -- "no: queue full" --> X1["RX worker frees<br/>refcnt - 1"]:::drop
    F -- "yes: reference moves to the TX worker" --> G{"Port found and<br/>driver accepted?"}:::tx
    G -- no --> X2["TX worker frees<br/>refcnt - 1"]:::drop
    G -- yes --> N["Driver frees after sending<br/>refcnt - 1"]:::nic

    E -- "no: run to completion" --> H{"Driver accepted?"}:::rx
    H -- no --> X3["RX worker frees<br/>refcnt - 1"]:::drop
    H -- yes --> N

    D -. "after the last egress port" .-> Z

    Z --> Y{"refcnt = 0?"}
    X1 --> Y
    X2 --> Y
    X3 --> Y
    N --> Y
    Y -- yes --> P["mbuf returns to its mempool"]:::nic
    Y -- no --> W["mbuf stays alive for<br/>the remaining holders"]

    classDef rx fill:#dbeafe,stroke:#1d4ed8,color:#172554
    classDef tx fill:#dcfce7,stroke:#15803d,color:#052e16
    classDef nic fill:#fef3c7,stroke:#b45309,color:#451a03
    classDef drop fill:#fee2e2,stroke:#b91c1c,color:#450a0a
```

Example with 4 ports. A packet arrives on port 0 and is flooded to ports 1, 2 and 3:

| Event | refcnt |
|---|---|
| Received on port 0 | 1 |
| Reference taken for port 1, 2, 3 | 2, 3, 4 |
| RX worker frees its own reference | 3 |
| Port 1, 2, 3 each sent or dropped | 2, 1, 0 |
| mbuf goes back to the pool | – |

The real order can differ, because a port may finish before the RX worker frees its reference. The count is atomic, so whichever release comes last returns the mbuf to the pool.

Source: [RX worker free](DP/Interface/dp_intf_recv_xmit.cpp#L462), [reference taken](DP/Interface/dp_intf_recv_xmit.cpp#L300), [TX worker release](DP/Interface/dp_intf_recv_xmit.cpp#L342)

## 8. Flooding the packet

The stack currently acts as a hub: every valid packet goes out of every physical port except the one it arrived on.

```mermaid
flowchart TD
    A["RX worker loop:<br/>for each port of this core, for each RX queue"]:::rx --> B["rte_eth_rx_burst()<br/>up to 32 packets"]:::rx
    B --> C["dp_pkt_entry_point(mbuf)<br/>ingress port = mbuf->port"]:::rx
    C --> D{"Port known, and at least<br/>an Ethernet header long?"}:::rx
    D -- no --> Z["Return to the RX loop"]:::rx
    D -- yes --> E["Print length, MACs, ethertype"]:::rx
    E --> F["dp_pkt_hub_xmit_flood(mbuf, ingress port)"]:::rx
    F --> G{"More intf_table[] entries?"}:::rx
    G -- no --> Z
    G -- yes --> H{"Ingress port, empty slot,<br/>or not physical?"}:::rx
    H -- "yes: skip" --> G
    H -- no --> I["dpdk_send_xmit_out(dp_intf, mbuf)<br/>refcnt + 1, same mbuf, no copy"]:::rx
    I --> J{"tx_worker_q?"}:::rx
    J -- yes --> K["Queue to the TX worker<br/>(section 5)"]:::tx
    J -- no --> L["Send directly under the spinlock<br/>(section 6)"]:::rx
    K --> G
    L --> G
    Z --> Y["rte_pktmbuf_free(mbuf)<br/>release the RX reference"]:::rx
    Y --> N["Next packet"]:::rx

    classDef rx fill:#dbeafe,stroke:#1d4ed8,color:#172554
    classDef tx fill:#dcfce7,stroke:#15803d,color:#052e16
```

- **The mbuf is read-only once flooding starts**, because every egress port sends the same buffer.
- **A drop on one port does not affect the others.** The return value of `dpdk_send_xmit_out()` is ignored, and the loop moves on.

Source: [dp_pkt_hub_xmit_flood()](DP/Interface/dp_intf_recv_xmit.cpp#L364), [dp_pkt_entry_point()](DP/Interface/dp_intf_recv_xmit.cpp#L383), [RX worker loop](DP/Interface/dp_intf_recv_xmit.cpp#L430)
