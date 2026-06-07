// inventory.h - First-fit contiguous inventory allocator
// Each weapon takes a certain number of slots. Weapons that don't fit
// get moved to long-term storage (LTS) automatically.

#pragma once

#include "shared.h"

// Check if a slot is empty
inline bool inv_slot_free(const Entity *e, int i) {
    return e->inv_slot[i] == W_NONE;
}

// Find first window of `len` contiguous free slots. Returns -1 if none found.
inline int inv_find_first_fit(const Entity *e, int len) {
    if (len <= 0 || len > INVENTORY_SIZE) return -1;
    int run = 0;
    for (int i = 0; i < INVENTORY_SIZE; ++i) {
        if (inv_slot_free(e, i)) {
            if (++run >= len) return i - len + 1;
        } else {
            run = 0;
        }
    }
    return -1;
}

// Place a weapon at the given start position, returns the instance ID
inline int inv_place(Entity *e, int weapon_id, int start) {
    int len = weapon_spec(weapon_id).slot_size;
    int inst = ++e->next_inst_id;
    for (int i = 0; i < len; ++i) {
        e->inv_slot[start + i] = weapon_id;
        e->inv_inst[start + i] = inst;
        e->inv_head[start + i] = (i == 0) ? 1 : 0;
    }
    return inst;
}

// Remove a weapon instance from inventory, returns its weapon ID
inline int inv_clear_instance(Entity *e, int instance_id) {
    int wid = W_NONE;
    for (int i = 0; i < INVENTORY_SIZE; ++i) {
        if (e->inv_inst[i] == instance_id && e->inv_slot[i] != W_NONE) {
            wid = e->inv_slot[i];
            e->inv_slot[i] = W_NONE;
            e->inv_inst[i] = 0;
            e->inv_head[i] = 0;
        }
    }
    return wid;
}

// Move an inventory item to long-term storage
inline void inv_evict_to_lts(Entity *e, int instance_id) {
    int wid = inv_clear_instance(e, instance_id);
    if (wid != W_NONE && e->lts_count < LTS_SIZE) {
        e->lts[e->lts_count++] = wid;
    }
}

// Make room for a weapon by evicting the minimum number of items to LTS.
// Artifacts can't be auto-evicted - player must release them manually.
inline bool inv_make_room(Entity *e, int needed, int *out_start) {
    int s = inv_find_first_fit(e, needed);
    if (s >= 0) { *out_start = s; return true; }

    // Collect eviction candidates (skip artifacts, they need manual release)
    int distinct[INVENTORY_SIZE]; int ndis = 0;
    for (int i = 0; i < INVENTORY_SIZE; ++i) {
        int inst = e->inv_inst[i];
        if (inst == 0 || !e->inv_head[i]) continue;
        int wid = e->inv_slot[i];
        if (wid == W_SOLAR_CORE || wid == W_LUNAR_BLADE ||
            wid == W_ECLIPSE_RELIC) continue;
        bool seen = false;
        for (int j = 0; j < ndis; ++j) if (distinct[j] == inst) { seen = true; break; }
        if (!seen) distinct[ndis++] = inst;
    }
    if (ndis == 0) return false;

    // Try all subsets to find minimum eviction that opens enough space
    auto try_subset = [&](unsigned mask) -> int {
        int tmp_slot[INVENTORY_SIZE];
        for (int i = 0; i < INVENTORY_SIZE; ++i) tmp_slot[i] = e->inv_slot[i];
        for (int b = 0; b < ndis; ++b) {
            if (!(mask & (1u << b))) continue;
            int inst = distinct[b];
            for (int i = 0; i < INVENTORY_SIZE; ++i)
                if (e->inv_inst[i] == inst) tmp_slot[i] = W_NONE;
        }
        int run = 0;
        for (int i = 0; i < INVENTORY_SIZE; ++i) {
            if (tmp_slot[i] == W_NONE) {
                if (++run >= needed) return i - needed + 1;
            } else run = 0;
        }
        return -1;
    };

    int cap = ndis;
    if (cap > 16) cap = 16;
    unsigned best_mask = 0;
    int best_count = cap + 1;
    for (unsigned m = 1; m < (1u << cap); ++m) {
        int c = __builtin_popcount(m);
        if (c >= best_count) continue;
        if (try_subset(m) >= 0) {
            best_mask = m;
            best_count = c;
        }
    }
    if (best_mask == 0) return false;

    // Evict the chosen weapons to LTS
    for (int b = 0; b < cap; ++b) {
        if (best_mask & (1u << b)) inv_evict_to_lts(e, distinct[b]);
    }
    int fit = inv_find_first_fit(e, needed);
    if (fit < 0) return false;
    *out_start = fit;
    return true;
}

// Add a weapon to inventory, evicting to LTS if needed
inline bool inv_add_weapon(Entity *e, int weapon_id, int *out_instance) {
    // If player already holds Solar Core + Lunar Blade (fills all 20 slots), reject
    bool has_solar = false, has_lunar = false;
    for (int i = 0; i < INVENTORY_SIZE; ++i) {
        if (!e->inv_head[i]) continue;
        if (e->inv_slot[i] == W_SOLAR_CORE)  has_solar = true;
        if (e->inv_slot[i] == W_LUNAR_BLADE) has_lunar = true;
    }
    if (has_solar && has_lunar && weapon_id != W_NONE) {
        return false;
    }

    int need = weapon_spec(weapon_id).slot_size;
    int s = -1;
    if (!inv_make_room(e, need, &s)) return false;
    int inst = inv_place(e, weapon_id, s);
    if (out_instance) *out_instance = inst;
    return true;
}

// Bring a weapon back from LTS into the main inventory
inline bool inv_swap_in_from_lts(Entity *e, int lts_index, int *out_instance) {
    if (lts_index < 0 || lts_index >= e->lts_count) return false;
    int wid = e->lts[lts_index];
    // Remove from LTS
    for (int i = lts_index; i < e->lts_count - 1; ++i) e->lts[i] = e->lts[i + 1];
    e->lts_count--;
    int inst;
    if (!inv_add_weapon(e, wid, &inst)) {
        // Failed - put it back in LTS
        e->lts[e->lts_count++] = wid;
        return false;
    }
    if (out_instance) *out_instance = inst;
    return true;
}

// List all distinct weapon instances in inventory
inline int inv_enumerate(const Entity *e, int *out_inst, int *out_weapon,
                         int max) {
    int n = 0;
    for (int i = 0; i < INVENTORY_SIZE && n < max; ++i) {
        if (e->inv_head[i]) {
            out_inst[n]   = e->inv_inst[i];
            out_weapon[n] = e->inv_slot[i];
            n++;
        }
    }
    return n;
}
