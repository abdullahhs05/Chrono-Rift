// resources.h - Artifact resource management and deadlock detection
// Handles locking/unlocking of shared artifacts (Solar Core, Lunar Blade, Eclipse Relic)
// and detects circular waits using DFS on the waits-for graph.

#pragma once

#include "shared.h"
#include "shm_util.h"

#include <string.h>

// Find artifact index by weapon ID
inline int artifact_index(GameState *gs, int weapon_id) {
    for (int i = 0; i < NUM_ARTIFACTS; ++i)
        if (gs->artifacts[i].weapon_id == weapon_id) return i;
    return -1;
}

// Try to lock an artifact for a given entity. Returns true if acquired.
// If the artifact is already held, registers entity as a waiter.
inline bool res_try_acquire(GameState *gs, int global_id, int weapon_id) {
    pthread_mutex_lock(&gs->resource_mutex);
    int ai = artifact_index(gs, weapon_id);
    if (ai < 0 || !gs->artifacts[ai].present) {
        pthread_mutex_unlock(&gs->resource_mutex);
        return false;
    }
    ArtifactSlot &a = gs->artifacts[ai];
    if (a.held_by_global == -1) {
        // Artifact is free, grab it
        a.held_by_global = global_id;
        int n = 0;
        for (int i = 0; i < a.waiter_count; ++i)
            if (a.waiters[i] != global_id) a.waiters[n++] = a.waiters[i];
        a.waiter_count = n;
        pthread_mutex_unlock(&gs->resource_mutex);
        return true;
    }
    // Already held by someone else - add us to wait list
    bool dup = false;
    for (int i = 0; i < a.waiter_count; ++i)
        if (a.waiters[i] == global_id) { dup = true; break; }
    if (!dup && a.waiter_count < MAX_PLAYERS + MAX_ENEMIES) {
        a.waiters[a.waiter_count++] = global_id;
    }
    pthread_mutex_unlock(&gs->resource_mutex);
    return false;
}

// Release an artifact held by the given entity
inline void res_release(GameState *gs, int global_id, int weapon_id) {
    pthread_mutex_lock(&gs->resource_mutex);
    int ai = artifact_index(gs, weapon_id);
    if (ai >= 0 && gs->artifacts[ai].held_by_global == global_id) {
        gs->artifacts[ai].held_by_global = -1;
    }
    pthread_mutex_unlock(&gs->resource_mutex);
}

// Release all artifacts held by an entity and remove from wait lists
inline void res_release_all(GameState *gs, int global_id) {
    pthread_mutex_lock(&gs->resource_mutex);
    for (int i = 0; i < NUM_ARTIFACTS; ++i) {
        if (gs->artifacts[i].held_by_global == global_id)
            gs->artifacts[i].held_by_global = -1;
        // Remove from waiter list
        int n = 0;
        for (int j = 0; j < gs->artifacts[i].waiter_count; ++j)
            if (gs->artifacts[i].waiters[j] != global_id)
                gs->artifacts[i].waiters[n++] = gs->artifacts[i].waiters[j];
        gs->artifacts[i].waiter_count = n;
    }
    pthread_mutex_unlock(&gs->resource_mutex);
}

// Deadlock detection using DFS on the waits-for graph.
// Checks if any entity is in a circular wait chain.
// Caller MUST hold gs->resource_mutex.
// Returns victim global_id if deadlock found, -1 otherwise.
inline int res_find_deadlock_victim(GameState *gs) {
    const int N = MAX_PLAYERS + MAX_ENEMIES;
    int holder_of[NUM_ARTIFACTS];
    for (int i = 0; i < NUM_ARTIFACTS; ++i)
        holder_of[i] = gs->artifacts[i].held_by_global;

    int victim = -1;
    for (int start = 0; start < N && victim < 0; ++start) {
        int visited[N] = {0};
        int stack[N];
        int top = 0;
        stack[top++] = start;
        visited[start] = 1;
        while (top > 0 && victim < 0) {
            int u = stack[--top];
            for (int ai = 0; ai < NUM_ARTIFACTS; ++ai) {
                ArtifactSlot &a = gs->artifacts[ai];
                // Check if u is waiting for this artifact
                bool u_waits = false;
                for (int k = 0; k < a.waiter_count; ++k)
                    if (a.waiters[k] == u) { u_waits = true; break; }
                if (!u_waits) continue;
                int h = holder_of[ai];
                if (h < 0) continue;
                if (h == start) { victim = start; break; }
                if (!visited[h]) {
                    visited[h] = 1;
                    stack[top++] = h;
                }
            }
        }
    }
    return victim;
}
