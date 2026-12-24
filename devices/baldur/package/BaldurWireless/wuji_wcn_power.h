/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Forwarding shim mapping WCN7860 refcounted power manager & Apps-SMMU lock
 * to BaldurPlatformIpc, while declaring the pure state-machine helpers in wuji_bt_proto.c.
 */
#ifndef WUJI_WCN_POWER_H
#define WUJI_WCN_POWER_H

#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"

#ifdef __cplusplus
extern "C" {
#endif

enum wuji_wcn_radio {
	WUJI_WCN_WLAN = BALDUR_WCN_WLAN,
	WUJI_WCN_BT   = BALDUR_WCN_BT,
};

#define WUJI_WCN_OWNER_WLAN BALDUR_WCN_OWNER_WLAN
#define WUJI_WCN_OWNER_BT   BALDUR_WCN_OWNER_BT

struct wuji_wcn_pwr_state {
	uint32_t owners;
	bool     shared_on;
	bool     wlan_rail_on;
	bool     bt_rail_on;
};

struct wuji_wcn_pwr_ops {
	bool noop;
	bool enable_shared;
	bool disable_shared;
	bool enable_wlan_ant;
	bool disable_wlan_ant;
	bool enable_bt_ant;
	bool disable_bt_ant;
	bool hold_bt_en_low;
};

int  wuji_wcn_pwr_plan_get(const struct wuji_wcn_pwr_state *st, unsigned radio,
                           struct wuji_wcn_pwr_ops *ops_out);
void wuji_wcn_pwr_finish_get(struct wuji_wcn_pwr_state *st, unsigned radio,
                             const struct wuji_wcn_pwr_ops *ops, bool ok,
                             struct wuji_wcn_pwr_ops *rollback_out);
int  wuji_wcn_pwr_plan_put(const struct wuji_wcn_pwr_state *st, unsigned radio,
                           struct wuji_wcn_pwr_ops *ops_out);
void wuji_wcn_pwr_finish_put(struct wuji_wcn_pwr_state *st, unsigned radio,
                             const struct wuji_wcn_pwr_ops *ops, bool ok);

static inline int      wuji_wcn_power_get(unsigned radio)           { return baldur_wcn_power_get(radio); }
static inline int      wuji_wcn_power_put(unsigned radio)           { return baldur_wcn_power_put(radio); }
static inline unsigned wuji_wcn_power_owners(void)                  { return baldur_wcn_power_owners(); }
static inline uint32_t wuji_wcn_power_rail_mask(void)               { return baldur_wcn_power_rail_mask(); }
static inline int      wuji_wcn_set_bt_en(bool high)                { return baldur_wcn_set_bt_en(high); }
static inline int      wuji_wcn_vote_pcie0_phy_rails(uint32_t *out) { return baldur_wcn_vote_pcie0_phy_rails(out); }
static inline int      wuji_apps_smmu_lock(void)                    { return baldur_apps_smmu_lock(); }
static inline void     wuji_apps_smmu_unlock(void)                  { baldur_apps_smmu_unlock(); }

#ifdef __cplusplus
}
#endif

#endif /* WUJI_WCN_POWER_H */
