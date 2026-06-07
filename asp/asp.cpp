// asp.cpp - Automated Strategic Process (NPC controller)
// Each enemy gets its own thread that waits for its turn,
// picks an action, and sends it back through shared memory.

#include "../arbiter/shared.h"
#include "../arbiter/shm_util.h"
#include "../arbiter/inventory.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include <pthread.h>

namespace {

GameState       *G_gs = nullptr;
volatile sig_atomic_t G_shutdown = 0;

// Thread table for routing stun signals to the right NPC
pthread_t G_npc_threads[MAX_ENEMIES];
int       G_npc_ready[MAX_ENEMIES] = {0};

// Thread-local RNG seed for independent random decisions
thread_local unsigned int T_rng = 1;

int rand_range(int lo, int hi) {
    if (hi < lo) return lo;
    return lo + (int)(rand_r(&T_rng) % (unsigned)(hi - lo + 1));
}

// Stun handler - pauses this thread for STUN_DURATION_SEC seconds
void on_sigusr2(int) {
    static thread_local volatile sig_atomic_t in_stun = 0;
    if (in_stun) return;
    in_stun = 1;
    time_t deadline = time(nullptr) + STUN_DURATION_SEC;
    while (time(nullptr) < deadline) {
        struct timespec ts { 0, 100000000 };
        nanosleep(&ts, nullptr);
    }
    in_stun = 0;
}

void on_sigterm(int) { G_shutdown = 1; }

// Routes stun signal from arbiter to the correct NPC thread
void on_sigusr1(int sig, siginfo_t *info, void *) {
    (void)sig;
    int idx = info->si_value.sival_int;
    if (idx < 0 || idx >= MAX_ENEMIES) return;
    if (!G_npc_ready[idx]) return;
    pthread_kill(G_npc_threads[idx], SIGUSR2);
}

// Set up all signal handlers
void install_signals() {
    struct sigaction sa1 {};
    sa1.sa_sigaction = on_sigusr1;
    sigemptyset(&sa1.sa_mask);
    sa1.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGUSR1, &sa1, nullptr);

    struct sigaction sa2 {};
    sa2.sa_handler = on_sigusr2;
    sigemptyset(&sa2.sa_mask);
    sa2.sa_flags = 0;
    sigaction(SIGUSR2, &sa2, nullptr);

    struct sigaction sat {};
    sat.sa_handler = on_sigterm;
    sigemptyset(&sat.sa_mask);
    sat.sa_flags = 0;
    sigaction(SIGTERM, &sat, nullptr);

    signal(SIGPIPE, SIG_IGN);
}

// NPC decision logic - picks an action based on game state
void npc_decide(GameState *gs, Entity *e) {
    pthread_mutex_lock(&gs->state_mutex);

    int gid = entity_global_id(0, e->local_id);

    // Try to grab an artifact if one is available
    for (int i = 0; i < NUM_ARTIFACTS; ++i) {
        const ArtifactSlot &a = gs->artifacts[i];
        if (!a.present) continue;
        if (a.held_by_global == gid) continue;
        bool already_waiting = false;
        for (int k = 0; k < a.waiter_count; ++k)
            if (a.waiters[k] == gid) { already_waiting = true; break; }
        if (already_waiting) continue;
        // Try to grab free artifacts (40% chance)
        if (a.held_by_global < 0 && rand_range(0, 99) < 40) {
            e->pending_action = ACT_ACQUIRE;
            e->action_target  = i;
            pthread_mutex_unlock(&gs->state_mutex);
            return;
        }
        // Sometimes contest held artifacts (12% chance) - can trigger deadlocks
        if (a.held_by_global >= 0 && rand_range(0, 99) < 12) {
            e->pending_action = ACT_ACQUIRE;
            e->action_target  = i;
            pthread_mutex_unlock(&gs->state_mutex);
            return;
        }
    }

    // If holding a weapon, 50% chance to use it instead of basic strike
    int held_insts[INVENTORY_SIZE], held_wids[INVENTORY_SIZE];
    int nheld = inv_enumerate(e, held_insts, held_wids, INVENTORY_SIZE);
    if (nheld > 0 && rand_range(0, 99) < 50) {
        // Pick the strongest weapon
        int best = 0;
        for (int i = 1; i < nheld; ++i) {
            if (weapon_spec(held_wids[i]).damage >
                weapon_spec(held_wids[best]).damage) best = i;
        }
        int alive_p[MAX_PLAYERS]; int np = 0;
        for (int i = 0; i < MAX_PLAYERS; ++i)
            if (gs->players[i].active && gs->players[i].alive) alive_p[np++] = i;
        if (np > 0) {
            e->pending_action = ACT_USE_WEAPON;
            e->action_param = held_insts[best];
            e->action_target = alive_p[rand_range(0, np - 1)];
            pthread_mutex_unlock(&gs->state_mutex);
            return;
        }
    }

    // Default: strike a random player (85%) or skip (15%)
    int alive[MAX_PLAYERS]; int n = 0;
    for (int i = 0; i < MAX_PLAYERS; ++i)
        if (gs->players[i].active && gs->players[i].alive) alive[n++] = i;
    if (n == 0) {
        e->pending_action = ACT_SKIP;
        pthread_mutex_unlock(&gs->state_mutex);
        return;
    }
    int target = alive[rand_range(0, n - 1)];
    if (rand_range(0, 99) < 85) {
        e->pending_action = ACT_STRIKE;
        e->action_target  = target;
    } else {
        e->pending_action = ACT_SKIP;
    }
    pthread_mutex_unlock(&gs->state_mutex);
}

// Main loop for each NPC thread
void *npc_thread(void *arg) {
    int idx = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    T_rng = (unsigned)G_gs->seed ^ (idx * 2654435761u) ^ (unsigned)getpid();
    if (T_rng == 0) T_rng = 1;
    Entity *e = &G_gs->enemies[idx];
    e->host_pid = getpid();

    // Allow this thread to receive stun signals
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGUSR2);
    pthread_sigmask(SIG_UNBLOCK, &s, nullptr);

    G_npc_threads[idx] = pthread_self();
    G_npc_ready[idx]   = 1;

    // Keep running until game ends; idle when dead, resume when respawned
    while (!G_shutdown && G_gs->phase != PHASE_QUIT &&
           G_gs->phase != PHASE_WIN  && G_gs->phase != PHASE_LOSE) {
        if (!e->active || !e->alive) {
            // Wait for respawn
            struct timespec t { 0, 100'000'000 };
            nanosleep(&t, nullptr);
            continue;
        }
        // Wait for our turn semaphore
        int rc;
        do {
            rc = sem_wait(&e->turn_sem);
        } while (rc != 0 && errno == EINTR);
        if (G_shutdown || G_gs->phase != PHASE_RUNNING) break;
        if (!e->alive) continue;

        npc_decide(G_gs, e);
        // Small delay to simulate thinking
        struct timespec pause { 0, 200'000'000 };
        nanosleep(&pause, nullptr);
        sem_post(&e->action_ready);
    }
    G_npc_ready[idx] = 0;
    return nullptr;
}

} // namespace

int main() {
    // Block SIGUSR2 on main thread so only NPC threads get stunned
    sigset_t block_all;
    sigemptyset(&block_all);
    sigaddset(&block_all, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &block_all, nullptr);

    install_signals();

    GameState *gs = shm_open_gamestate(false);
    if (!gs) {
        fprintf(stderr, "[asp] shared memory not available\n");
        return 1;
    }
    G_gs = gs;
    gs->asp_pid = getpid();

    // Wait for arbiter to finish setup
    while (gs->phase == PHASE_SETUP && !G_shutdown) {
        struct timespec t { 0, 100'000'000 };
        nanosleep(&t, nullptr);
    }

    // Spawn one thread per enemy slot (threads idle when slot is empty/dead)
    pthread_t tids[MAX_ENEMIES];
    int spawned = 0;
    for (int i = 0; i < MAX_ENEMIES; ++i) {
        gs->enemies[i].host_pid = getpid();
        pthread_create(&tids[spawned++], nullptr, npc_thread,
                       reinterpret_cast<void *>((intptr_t)i));
    }

    shm_log(gs, "[asp] %d NPC slot threads running (waves enabled)", spawned);

    // Wait for game to end
    while (!G_shutdown && gs->phase == PHASE_RUNNING) {
        struct timespec t { 0, 250'000'000 };
        nanosleep(&t, nullptr);
    }

    // Clean up: wake stuck threads and join them
    for (int i = 0; i < MAX_ENEMIES; ++i) sem_post(&gs->enemies[i].turn_sem);
    for (int i = 0; i < spawned; ++i) pthread_join(tids[i], nullptr);

    return 0;
}
