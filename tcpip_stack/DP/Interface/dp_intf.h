#ifndef __DP_INTF__
#define __DP_INTF__

#include <cstdint>
#include <rte_spinlock.h>

#include "intf_const.h"
#include "../../libs/common/cmn_struct.h"

typedef struct ll_pkt_q_ ll_pkt_q_t;

typedef struct dp_intf_ {

    alignas(8) char if_name[DP_INTF_NAME];
    alignas(8) DP_InterfaceType_t if_type;
    alignas(8) uint32_t port_id;
    alignas(8) uint32_t ip_addr;
    alignas(8) uint8_t mask;
    alignas(8) bool is_up;
    alignas(8) mac_addr_t mac_add;

    alignas(8) uint16_t dpdk_max_rx_queues;
    alignas(8) uint16_t dpdk_max_tx_queues;
    alignas(8) uint8_t tx_q_selector;

    alignas(8) rte_spinlock_t **tx_q_spinlock;
    alignas(8) ll_pkt_q_t *tx_worker_q;

} __attribute__((aligned(8))) dp_intf_t;;


#endif 