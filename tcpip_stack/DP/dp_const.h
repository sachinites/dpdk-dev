#ifndef __DP_CONST__
#define __DP_CONST__

#define DEFAULT_NUMA_NODE 0

/* DPDK RX ring depth (must match dp_intf_recv_xmit RX_RING_SIZE). */
#define DP_DPDK_RX_RING_SIZE 1024
#define DP_DPDK_TX_RING_SIZE 1024

/* Lower bound and extra mbufs for stack/TX when sizing per-NUMA mbuf pools. */
#define DP_MBUF_POOL_MIN_SIZE   8192

#define DP_MBUF_POOL_GRACE   8192

#endif /* __DP_CONST__ */