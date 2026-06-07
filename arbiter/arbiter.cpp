// arbiter.cpp - Main game server process
// Creates shared memory, launches hip/asp, runs the scheduler,
// handles combat, drops, artifacts, and deadlock detection.

#include "shared.h"
#include "shm_util.h"
#include "inventory.h"
#include "resources.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <csignal>
#include <ctime>
#include <string>
#include <unistd.h>
#include <sys/wait.h>
#include <fcntl.h>

namespace {

GameState *G_gs = nullptr;
// Signal-safe shutdown flags
volatile sig_atomic_t G_shutdown = 0;
volatile sig_atomic_t G_ultimate_ended = 0;
FILE *G_trace = nullptr;   // turnaround trace file

long long now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
}

// ---------- RNG ----------
unsigned int G_rng = 1;

int rand_range(int lo, int hi) {
    if (hi < lo) return lo;
    return lo + (int)(rand_r(&G_rng) % (unsigned)(hi - lo + 1));
}

void on_sigterm(int) {
    // Quit condition: hip sends SIGTERM when the user selects Quit.
    G_shutdown = 1;
}

void on_sigalrm(int) {
    // Fires 10 s after arbiter sent SIGSTOP to asp. Signal to resume ASP.
    G_ultimate_ended = 1;
}

// Clean up shared memory on crash signals
void on_fatal_signal(int sig) {
    shm_unlink(SHM_NAME);
    signal(sig, SIG_DFL);
    raise(sig);
}

void atexit_cleanup() {
    shm_unlink(SHM_NAME);
}

void install_signals() {
    struct sigaction sa_term {};
    sa_term.sa_handler = on_sigterm;
    sigemptyset(&sa_term.sa_mask);
    sa_term.sa_flags = 0;
    sigaction(SIGTERM, &sa_term, nullptr);
    sigaction(SIGINT, &sa_term, nullptr);   // Ctrl-C also unlinks shm.

    struct sigaction sa_alrm {};
    sa_alrm.sa_handler = on_sigalrm;
    sigemptyset(&sa_alrm.sa_mask);
    sa_alrm.sa_flags = SA_RESTART;
    sigaction(SIGALRM, &sa_alrm, nullptr);

    // Crash-path cleanup: don't leave /chrono_rift_shm behind on SEGV/ABRT.
    struct sigaction sa_fatal {};
    sa_fatal.sa_handler = on_fatal_signal;
    sigemptyset(&sa_fatal.sa_mask);
    sa_fatal.sa_flags = SA_RESETHAND;
    sigaction(SIGSEGV, &sa_fatal, nullptr);
    sigaction(SIGABRT, &sa_fatal, nullptr);
    sigaction(SIGBUS,  &sa_fatal, nullptr);
    sigaction(SIGFPE,  &sa_fatal, nullptr);

    // Normal exit: also unlink the segment.
    atexit(atexit_cleanup);

    // Ignore SIGPIPE — we don't use pipes but child exit churn can still fire
    // it via internal plumbing.
    signal(SIGPIPE, SIG_IGN);
    // Reap zombies
    signal(SIGCHLD, SIG_IGN);
}

// ---------- Initialize game state ----------
void init_pshared_mutex(pthread_mutex_t *m) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
}

void init_pshared_sem(sem_t *s, unsigned int val) {
    sem_init(s, /*pshared*/ 1, val);
}

void init_entity_defaults(Entity *e) {
    memset(e, 0, sizeof(*e));
    init_pshared_sem(&e->turn_sem, 0);
    init_pshared_sem(&e->action_ready, 0);
}

void init_game_state(GameState *gs, int seed, int num_players) {
    memset(gs, 0, sizeof(*gs));
    init_pshared_mutex(&gs->state_mutex);
    init_pshared_mutex(&gs->resource_mutex);
    init_pshared_mutex(&gs->log_mutex);

    gs->seed = seed;
    gs->phase = PHASE_SETUP;
    gs->num_players = num_players;
    gs->active_global = -1;
    gs->arbiter_pid = getpid();

    for (int i = 0; i < MAX_PLAYERS; ++i) init_entity_defaults(&gs->players[i]);
    for (int i = 0; i < MAX_ENEMIES; ++i) init_entity_defaults(&gs->enemies[i]);

    // Derived stats per roll-number seed. The seed here is an int — callers
    // pass the digit-sequence of the roll number (e.g. 240673). Compute the
    // last-digit / last-two / full value from that.
    int roll = seed;
    int last_digit  = roll % 10;
    int second_last = (roll / 10) % 10;
    int last_two    = roll % 100;

    int player_speed = (num_players > 0) ? (100 / num_players) : 100;

    for (int i = 0; i < num_players; ++i) {
        Entity &p = gs->players[i];
        p.active = 1;
        p.is_player = 1;
        p.local_id = i;
        p.alive = 1;
        p.max_hp = roll + rand_range(100, 1000);
        p.hp = p.max_hp;
        p.damage = last_digit + 10;
        p.speed = player_speed;
        p.max_stamina = 100;
        p.stamina = 0;
        snprintf(p.name, NAME_LEN, "P%d", i + 1);
    }

    int ne = 9; // rand_range(2, MAX_ENEMIES);
    gs->num_enemies = ne;
    gs->total_enemies_spawned = ne;
    for (int i = 0; i < ne; ++i) {
        Entity &e = gs->enemies[i];
        e.active = 1;
        e.is_player = 0;
        e.local_id = i;
        e.alive = 1;
        e.max_hp = last_two + rand_range(50, 200);
        e.hp = e.max_hp;
        e.damage = second_last + 10;
        e.speed = rand_range(10, 30);
        e.max_stamina = 150;
        e.stamina = 0;
        snprintf(e.name, NAME_LEN, "E%d", i + 1);

        // Equip starting enemies with random weapons from the pool (3 to 8)
        int pool_wid = rand_range(W_IRON_HALBERD, W_SPLINTER_STICK);
        int inst;
        inv_add_weapon(&e, pool_wid, &inst);
    }

    // Artifact table
    gs->artifacts[0] = {W_SOLAR_CORE,    1, -1, 0, {}};
    gs->artifacts[1] = {W_LUNAR_BLADE,   1, -1, 0, {}};
    gs->artifacts[2] = {W_ECLIPSE_RELIC, 0, -1, 0, {}};  // appears dynamically
}

// ---------- Scheduler ----------

// Pick the next entity to act (whoever reached full stamina first)
int scheduler_pick(GameState *gs) {
    int pick = -1;
    long long best_full = 0;
    auto consider = [&](const Entity &e, int gid) {
        if (!e.active || !e.alive || e.stunned) return;
        if (e.stamina < e.max_stamina) return;
        long long t = e.last_full_at_ns;
        if (pick < 0 || (t > 0 && (best_full == 0 || t < best_full))) {
            pick = gid;
            best_full = t;
        }
    };
    for (int i = 0; i < MAX_PLAYERS; ++i)
        consider(gs->players[i], entity_global_id(1, i));
    for (int i = 0; i < MAX_ENEMIES; ++i)
        consider(gs->enemies[i], entity_global_id(0, i));
    return pick;
}

// Apply an entity's chosen action. Returns true if the game ended.
void apply_action(GameState *gs, Entity *actor);

// Forward declarations
void handle_entity_death(GameState *gs, Entity *dead);

// Spawn a new wave of enemies into empty slots
// Keeps spawning until enough total enemies exist to reach the kill goal
int spawn_enemy_wave(GameState *gs) {
    // Compute pool of free slots.
    int free_slots[MAX_ENEMIES]; int nfree = 0;
    for (int i = 0; i < MAX_ENEMIES; ++i) {
        if (!gs->enemies[i].active || !gs->enemies[i].alive)
            free_slots[nfree++] = i;
    }
    if (nfree == 0) return 0;

    // Wave size: 2..min(4, free) but capped by remaining-to-goal headroom.
    int remaining = KILL_GOAL - gs->enemies_killed;
    if (remaining <= 0) return 0;
    int desired = rand_range(2, 4);
    if (desired > nfree) desired = nfree;
    if (desired > remaining + 2) desired = remaining + 2;  // a bit of overflow

    int roll = gs->seed;
    int last_two = roll % 100;
    int second_last = (roll / 10) % 10;

    int spawned = 0;
    for (int k = 0; k < desired; ++k) {
        int idx = free_slots[k];
        Entity &e = gs->enemies[idx];
        // Reset entity state but keep already-initialised semaphores.
        e.active = 1;
        e.is_player = 0;
        e.local_id = idx;
        e.alive = 1;
        e.stunned = 0;
        e.stun_until = 0;
        e.max_hp = last_two + rand_range(50, 200);
        e.hp = e.max_hp;
        e.damage = second_last + 10;
        e.speed = rand_range(10, 30);
        e.max_stamina = 150;
        e.stamina = 0;
        e.pending_action = ACT_NONE;
        e.last_full_at_ns = 0;
        e.last_turn_start_ns = 0;
        e.total_burst_ns = 0;
        e.turns_taken = 0;
        // Inventory/LTS already memset at process start; survivors of past
        // waves may keep their items. For freshly-spawned enemies we wipe.
        for (int s = 0; s < INVENTORY_SIZE; ++s) {
            e.inv_slot[s] = W_NONE;
            e.inv_inst[s] = 0;
            e.inv_head[s] = 0;
        }
        e.next_inst_id = 1;
        e.lts_count = 0;
        snprintf(e.name, NAME_LEN, "E%d", idx + 1);

        // Equip enemy with a random weapon from the pool (3 to 8)
        // so they use the correct damage table.
        int pool_wid = rand_range(W_IRON_HALBERD, W_SPLINTER_STICK);
        int inst;
        inv_add_weapon(&e, pool_wid, &inst);

        gs->total_enemies_spawned++;
        spawned++;
    }
    if (spawned > 0) {
        gs->last_wave_announce = time(nullptr);
        shm_log(gs, "[WAVE] %d new enemies have entered the rift!", spawned);
    }
    return spawned;
}

void scheduler_tick(GameState *gs) {
    pthread_mutex_lock(&gs->state_mutex);

    // Enforce 1 Hz stamina tick rate
    static long long last_tick_ns = 0;
    long long t_now_ns = now_ns();
    bool do_accrual = (t_now_ns - last_tick_ns) >= 1'000'000'000LL;
    if (do_accrual) last_tick_ns = t_now_ns;

    // Clear expired stuns
    time_t now = time(nullptr);
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        Entity &e = gs->players[i];
        if (e.stunned && now >= e.stun_until) {
            e.stunned = 0;
            shm_log(gs, "[STUN] %s recovered", e.name);
        }
    }
    for (int i = 0; i < MAX_ENEMIES; ++i) {
        Entity &e = gs->enemies[i];
        if (e.stunned && now >= e.stun_until) {
            e.stunned = 0;
            shm_log(gs, "[STUN] %s recovered", e.name);
        }
    }

    // Accrue stamina when no one is acting
    auto accrue = [&](Entity &e) {
        if (!e.active || !e.alive || e.stunned) return;
        bool was_full = (e.stamina >= e.max_stamina);
        if (e.stamina < e.max_stamina) {
            e.stamina += e.speed;
            if (e.stamina > e.max_stamina) e.stamina = e.max_stamina;
        }
        // Record the instant this entity first became turn-ready so we can
        // measure wait-to-act time.
        if (!was_full && e.stamina >= e.max_stamina) {
            e.last_full_at_ns = now_ns();
        }
    };
    if (gs->active_global < 0 && do_accrual) {
        for (int i = 0; i < MAX_PLAYERS; ++i) accrue(gs->players[i]);
        for (int i = 0; i < MAX_ENEMIES; ++i) accrue(gs->enemies[i]);
    }

    // Expire any pending weapon drops whose deadline has passed.
    for (int di = 0; di < MAX_PENDING_DROPS; ++di) {
        auto &pd = gs->pending_drops[di];
        if (pd.weapon == W_NONE || !pd.open) continue;
        if (now < pd.deadline) continue;
        int wid = pd.weapon;
        int cands[MAX_ENEMIES]; int nc = 0;
        for (int i = 0; i < MAX_ENEMIES; ++i)
            if (gs->enemies[i].active && gs->enemies[i].alive) cands[nc++] = i;
        if (nc > 0) {
            int ei = cands[rand_r(&G_rng) % (unsigned)nc];
            int inst;
            if (inv_add_weapon(&gs->enemies[ei], wid, &inst)) {
                shm_log(gs, "[DROP] %s expired — E%d grabbed %s",
                        weapon_spec(wid).name, ei + 1, weapon_spec(wid).name);
            }
        }
        pd.weapon = W_NONE;
        pd.open = 0;
    }

    // If no enemies are alive and we still need kills, spawn another wave
    {
        int alive_e = 0;
        for (int i = 0; i < MAX_ENEMIES; ++i)
            if (gs->enemies[i].active && gs->enemies[i].alive) alive_e++;
        if (alive_e == 0 && gs->enemies_killed < KILL_GOAL) {
            spawn_enemy_wave(gs);
        }
    }

    // Pick next actor if none active.
    if (gs->active_global < 0) {
        int g = scheduler_pick(gs);
        if (g >= 0) {
            gs->active_global = g;
            Entity *e = entity_by_global(gs, g);
            e->pending_action = ACT_NONE;
            long long t = now_ns();
            if (e->last_full_at_ns > 0)
                e->total_wait_ns += (t - e->last_full_at_ns);
            e->last_turn_start_ns = t;
            // Post turn semaphore to wake the owning thread.
            sem_post(&e->turn_sem);
            shm_log(gs, "[TURN] %s begins turn (stamina=%d)",
                    e->name, e->stamina);
            if (G_trace) {
                fprintf(G_trace, "%lld,turn_start,%s\n", t, e->name);
            }
        }
    }

    pthread_mutex_unlock(&gs->state_mutex);
}

// Wait for entity to submit their action (NPCs timeout after 3 seconds)
bool wait_for_action(GameState *gs, Entity *actor, int timeout_sec) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += timeout_sec;

    while (true) {
        // Wake at most every second so we can poll G_shutdown and (in MP
        // mode) the liveness of the owning hip process. The outer deadline
        // is still enforced — sem_timedwait returns ETIMEDOUT once we go
        // past it.
        struct timespec slice;
        clock_gettime(CLOCK_REALTIME, &slice);
        slice.tv_sec += 1;
        if (slice.tv_sec > deadline.tv_sec ||
            (slice.tv_sec == deadline.tv_sec && slice.tv_nsec > deadline.tv_nsec)) {
            slice = deadline;
        }
        int r = sem_timedwait(&actor->action_ready, &slice);
        if (r == 0) return true;
        if (errno == EINTR) {
            if (G_shutdown) return false;
            continue;
        }
        if (errno == ETIMEDOUT) {
            // SIGTERM / SIGINT arrival should drop us out promptly so the
            // scheduler loop can observe G_shutdown.
            if (G_shutdown) return false;
            // MP crash detection: if we're waiting on a player whose hip
            // process has died, abort early so the scheduler can end the
            // game (without this, we'd wait the full 120 s player timeout).
            if (gs->multiplayer_mode && actor->is_player) {
                int slot = actor->local_id;
                if (gs->joined[slot] && gs->hip_pids[slot] > 0 &&
                    kill(gs->hip_pids[slot], 0) == -1 && errno == ESRCH) {
                    return false;
                }
            }
            // Past the real deadline?
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            if (now.tv_sec > deadline.tv_sec ||
                (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
                return false;
            // Otherwise just a slice expiry — keep waiting.
            continue;
        }
        return false;
    }
}

void scheduler_loop(GameState *gs) {
    while (!G_shutdown) {
        // Handle deferred signal actions safely in the main loop
        if (G_shutdown) {
            pthread_mutex_lock(&gs->state_mutex);
            if (gs->phase == PHASE_RUNNING) gs->phase = PHASE_QUIT;
            pthread_mutex_unlock(&gs->state_mutex);
        }
        if (G_ultimate_ended) {
            G_ultimate_ended = 0;
            if (gs->asp_pid > 0) kill(gs->asp_pid, SIGCONT);
            pthread_mutex_lock(&gs->state_mutex);
            gs->ultimate_active = 0;
            pthread_mutex_unlock(&gs->state_mutex);
            shm_log(gs, "[ULT] Ultimate pause ended — ASP resumed");
        }

        // Stability Fix: In MP mode, verify that all joined HIP processes 
        // are still alive. If one crashes, end the game to avoid hangs.
        if (gs->multiplayer_mode && gs->phase == PHASE_RUNNING) {
            for (int i = 0; i < MAX_PLAYERS; ++i) {
                if (gs->players[i].active && gs->joined[i] && gs->hip_pids[i] > 0) {
                    if (kill(gs->hip_pids[i], 0) == -1 && errno == ESRCH) {
                        shm_log(gs, "[CRASH] Player %d (pid %d) died unexpectedly", i+1, gs->hip_pids[i]);
                        pthread_mutex_lock(&gs->state_mutex);
                        gs->phase = PHASE_QUIT;
                        pthread_mutex_unlock(&gs->state_mutex);
                        G_shutdown = 1;
                        break;
                    }
                }
            }
        }

        scheduler_tick(gs);

        // If someone is acting, wait for their action
        // Only one entity acts at a time, protected by state_mutex
        pthread_mutex_lock(&gs->state_mutex);
        int active = gs->active_global;
        Entity *actor = active >= 0 ? entity_by_global(gs, active) : nullptr;
        pthread_mutex_unlock(&gs->state_mutex);

        if (actor) {
            int to = actor->is_player ? 120 : NPC_TURN_TIMEOUT_SEC;
            bool got = wait_for_action(gs, actor, to);
            if (!got) {
                // NPC timeout -> auto-skip
                actor->pending_action = ACT_SKIP;
                shm_log(gs, "[TIMEOUT] %s did not respond — auto Skip",
                        actor->name);
            }
            int submitted_action = actor->pending_action;
            apply_action(gs, actor);
            // Clear active unless the action triggered ultimate (which also
            // consumes the turn).
            pthread_mutex_lock(&gs->state_mutex);
            long long t_end = now_ns();
            if (actor->last_turn_start_ns > 0)
                actor->total_burst_ns += (t_end - actor->last_turn_start_ns);
            actor->turns_taken++;
            actor->last_full_at_ns = 0;
            actor->last_turn_start_ns = 0;
            if (G_trace) {
                fprintf(G_trace, "%lld,turn_end,%s,action=%d\n",
                        t_end, actor->name, actor->pending_action);
            }
            // ACT_SKIP retains half stamina; don't wipe it.
            if (submitted_action != ACT_SKIP) actor->stamina = 0;
            gs->active_global = -1;
            // Check win/lose.
            int alive_players = 0;
            for (int i = 0; i < MAX_PLAYERS; ++i)
                if (gs->players[i].active && gs->players[i].alive) alive_players++;
            if (alive_players == 0) {
                gs->phase = PHASE_LOSE;
                G_shutdown = 1;
            }
            if (gs->enemies_killed >= KILL_GOAL) {
                gs->phase = PHASE_WIN;
                G_shutdown = 1;
            }
            // Demo mode auto-quit after N total player turns — guarantees
            // reproducible runs for the report regardless of combat outcome.
            if (gs->demo_mode && gs->demo_max_turns > 0) {
                int total = 0;
                for (int i = 0; i < MAX_PLAYERS; ++i)
                    total += gs->players[i].turns_taken;
                if (total >= gs->demo_max_turns) {
                    gs->phase = PHASE_QUIT;
                    G_shutdown = 1;
                }
            }
            pthread_mutex_unlock(&gs->state_mutex);
        }

        // Sleep until next tick. We use 200 ms slices so we can react to
        // shutdown without a noticeable delay.
        struct timespec slice { 0, 200'000'000 };
        nanosleep(&slice, nullptr);
    }
}

// ---------- Death handling and weapon drops ----------
void handle_entity_death(GameState *gs, Entity *dead) {
    shm_log(gs, "[DEATH] %s has fallen", dead->name);
    dead->alive = 0;
    dead->stamina = 0;
    // Release artifacts held by the dead entity.
    res_release_all(gs, entity_global_id(dead->is_player, dead->local_id));

    if (!dead->is_player) {
        gs->enemies_killed++;
        
        // Requirement: NPC-held weapons are NOT dropped.
        // Instead, we implement "World Drops": a random weapon from the pool
        // appears in the game world when an enemy is defeated (40% chance).
        int wid = W_NONE;
        if (rand_range(1, 100) <= 40) {
            wid = rand_range(W_IRON_HALBERD, W_SPLINTER_STICK);
        }

        if (wid != W_NONE) {
            // Offer to first alive player; if declined/timed out, an enemy
            // picks it up. Use a free slot in pending_drops[] so multiple
            // simultaneous deaths don't lose drops.
            int alive_players = 0;
            for (int i = 0; i < MAX_PLAYERS; ++i)
                if (gs->players[i].active && gs->players[i].alive) alive_players++;
            if (alive_players > 0) {
                int slot = -1;
                for (int i = 0; i < MAX_PENDING_DROPS; ++i) {
                    if (gs->pending_drops[i].weapon == W_NONE) { slot = i; break; }
                }
                if (slot >= 0) {
                    gs->pending_drops[slot].weapon = wid;
                    gs->pending_drops[slot].open = 1;
                    gs->pending_drops[slot].deadline =
                        time(nullptr) + DROP_PICKUP_WINDOW_SEC;
                    shm_log(gs, "[DROP] %s dropped %s — any player may pick it up within %ds",
                            dead->name, weapon_spec(wid).name, DROP_PICKUP_WINDOW_SEC);
                } else {
                    shm_log(gs, "[DROP] %s dropped %s but no drop slot free — lost",
                            dead->name, weapon_spec(wid).name);
                }
            }
        }
        // Reveal the Eclipse Relic dynamically between kill #2 and #5 based on seed.
        if (!gs->artifacts[2].present && gs->enemies_killed >= (2 + (gs->seed % 4))) {
            gs->artifacts[2].present = 1;
            shm_log(gs, "[ARTIFACT] Eclipse Relic has appeared!");
        }
    }
}

// ---------- Stun ----------
void deliver_stun(GameState *gs, Entity *target) {
    // Mark stun state + fire signal asynchronously at the host process.
    target->stunned = 1;
    target->stun_until = time(nullptr) + STUN_DURATION_SEC;
    union sigval sv;
    sv.sival_int = target->local_id;
    if (target->host_pid > 0) {
        // SIGUSR1 carries the local_id; host process dispatches to the
        // specific thread via pthread_kill internally.
        sigqueue(target->host_pid, SIGUSR1, sv);
    }
    shm_log(gs, "[STUN] %s was stunned for %ds",
            target->name, STUN_DURATION_SEC);
}

// ---------- Execute actions ----------
void apply_action(GameState *gs, Entity *actor) {
    pthread_mutex_lock(&gs->state_mutex);
    int action = actor->pending_action;
    int tgt    = actor->action_target;
    int param  = actor->action_param;

    auto apply_damage_to_player = [&](int pid, int dmg) {
        Entity &p = gs->players[pid];
        if (!p.active || !p.alive) return;
        p.hp -= dmg;
        shm_log(gs, "[HIT] %s -> P%d for %d dmg (hp %d)",
                actor->name, pid + 1, dmg, p.hp);
        if (p.hp <= 0) handle_entity_death(gs, &p);
    };
    auto apply_damage_to_enemy = [&](int eid, int dmg) {
        Entity &e = gs->enemies[eid];
        if (!e.active || !e.alive) return;
        e.hp -= dmg;
        shm_log(gs, "[HIT] %s -> E%d for %d dmg (hp %d)",
                actor->name, eid + 1, dmg, e.hp);
        if (e.hp <= 0) handle_entity_death(gs, &e);
    };

    switch (action) {
    case ACT_STRIKE: {
        if (actor->is_player) apply_damage_to_enemy(tgt, actor->damage);
        else                  apply_damage_to_player(tgt, actor->damage);
        break;
    }
    case ACT_EXHAUST: {
        if (actor->is_player) {
            Entity &e = gs->enemies[tgt];
            e.stamina = std::max(0, e.stamina - actor->damage);
            shm_log(gs, "[EXH] %s drained %d stamina from E%d",
                    actor->name, actor->damage, tgt + 1);
        }
        break;
    }
    case ACT_USE_WEAPON: {
        // param = weapon instance id in actor's inventory.
        int wid = W_NONE;
        for (int i = 0; i < INVENTORY_SIZE; ++i)
            if (actor->inv_inst[i] == param) { wid = actor->inv_slot[i]; break; }
        if (wid == W_NONE) {
            shm_log(gs, "[USE] %s tried to use an unknown weapon -> Skip",
                    actor->name);
            break;
        }
        int dmg = weapon_spec(wid).damage;
        if (actor->is_player) apply_damage_to_enemy(tgt, dmg);
        else                  apply_damage_to_player(tgt, dmg);
        shm_log(gs, "[USE] %s wields %s (%d dmg)",
                actor->name, weapon_spec(wid).name, dmg);
        // High-tier attacks stun their target
        // attacks can stun"). The three artifact weapons qualify.
        if (wid == W_SOLAR_CORE || wid == W_LUNAR_BLADE || wid == W_ECLIPSE_RELIC) {
            Entity *victim = actor->is_player
                             ? &gs->enemies[tgt] : &gs->players[tgt];
            if (victim && victim->active && victim->alive) deliver_stun(gs, victim);
        }
        break;
    }
    case ACT_SWAP_IN: {
        int inst;
        if (inv_swap_in_from_lts(actor, param, &inst)) {
            shm_log(gs, "[SWAP] %s swapped in from LTS slot %d",
                    actor->name, param);
        } else {
            shm_log(gs, "[SWAP] %s swap-in failed", actor->name);
        }
        break;
    }
    case ACT_HEAL: {
        int amt = actor->max_hp / 10;
        actor->hp = std::min(actor->max_hp, actor->hp + amt);
        shm_log(gs, "[HEAL] %s healed %d hp (hp %d)",
                actor->name, amt, actor->hp);
        break;
    }
    case ACT_SKIP: {
        actor->stamina = actor->max_stamina / 2;
        shm_log(gs, "[SKIP] %s skipped", actor->name);
        pthread_mutex_unlock(&gs->state_mutex);
        return;   // preserve half-stamina (skip behaviour)
    }
    case ACT_ULTIMATE: {
        // Need both Solar Core and Lunar Blade to use ultimate
        bool has_solar = false, has_lunar = false;
        for (int i = 0; i < INVENTORY_SIZE; ++i) {
            if (!actor->inv_head[i]) continue;
            if (actor->inv_slot[i] == W_SOLAR_CORE)  has_solar = true;
            if (actor->inv_slot[i] == W_LUNAR_BLADE) has_lunar = true;
        }
        if (!has_solar || !has_lunar) {
            shm_log(gs,
                "[ULT] %s attempted Ultimate without both artifacts (SC=%d LB=%d)",
                actor->name, has_solar, has_lunar);
            break;
        }
        // If already active, just extend the timer
        if (gs->ultimate_active) {
            gs->ultimate_until = time(nullptr) + ULTIMATE_PAUSE_SEC;
            alarm(ULTIMATE_PAUSE_SEC);   // replaces any pending alarm
            shm_log(gs, "[ULT] %s re-triggered Ultimate — pause extended to 10s",
                    actor->name);
        } else {
            shm_log(gs, "[ULT] %s triggers Ultimate — ASP paused 10s",
                    actor->name);
            gs->ultimate_active = 1;
            gs->ultimate_until = time(nullptr) + ULTIMATE_PAUSE_SEC;
            if (gs->asp_pid > 0) kill(gs->asp_pid, SIGSTOP);
            // alarm() will fire on_sigalrm which sets G_ultimate_ended;
            // scheduler_loop sees it and SIGCONTs asp.
            alarm(ULTIMATE_PAUSE_SEC);
        }
        // Damage all alive enemies for big burst.
        for (int i = 0; i < MAX_ENEMIES; ++i) {
            Entity &e = gs->enemies[i];
            if (e.active && e.alive) {
                e.hp -= 200;
                shm_log(gs, "[ULT] E%d takes 200 dmg", i + 1);
                if (e.hp <= 0) handle_entity_death(gs, &e);
            }
        }
        break;
    }
    case ACT_PICKUP: {
        // action_param holds the pending_drops[] slot index (set by hip).
        int slot = (param >= 0 && param < MAX_PENDING_DROPS) ? param : -1;
        if (slot < 0) {
            // Fallback: pick the first open drop.
            for (int i = 0; i < MAX_PENDING_DROPS; ++i) {
                if (gs->pending_drops[i].weapon != W_NONE &&
                    gs->pending_drops[i].open) { slot = i; break; }
            }
        }
        if (slot >= 0 && actor->is_player &&
            gs->pending_drops[slot].weapon != W_NONE &&
            gs->pending_drops[slot].open) {
            int wid = gs->pending_drops[slot].weapon;
            int inst;
            if (inv_add_weapon(actor, wid, &inst)) {
                shm_log(gs, "[PICK] P%d picked up %s",
                        actor->local_id + 1, weapon_spec(wid).name);
            } else {
                shm_log(gs, "[PICK] P%d inventory too full",
                        actor->local_id + 1);
            }
            gs->pending_drops[slot].weapon = W_NONE;
            gs->pending_drops[slot].open = 0;
        }
        break;
    }
    case ACT_DECLINE: {
        // Declining doesn't immediately hand it to enemies — other players
        // still get a chance. Only expire it when the deadline passes (the
        // scheduler_loop enforces that).
        break;
    }
    case ACT_ACQUIRE: {
        int ai = tgt;
        if (ai < 0 || ai >= NUM_ARTIFACTS) {
            shm_log(gs, "[ACQ] %s invalid artifact index %d", actor->name, ai);
            break;
        }
        int wid = gs->artifacts[ai].weapon_id;
        int gid = entity_global_id(actor->is_player, actor->local_id);
        // Must actually carry the artifact in inventory too — but for the
        // purposes of the resource table we treat "acquire" as locking the
        // shared artifact. A successful acquire also places an instance
        // into inventory if there's room.
        if (!gs->artifacts[ai].present) {
            shm_log(gs, "[ACQ] %s tried to lock %s (not yet present)",
                    actor->name, weapon_spec(wid).name);
            break;
        }

        // Try to lock the artifact
        bool ok = res_try_acquire(gs, gid, wid);
        if (ok) {
            int inst;
            if (inv_add_weapon(actor, wid, &inst)) {
                shm_log(gs, "[ACQ] %s LOCKED %s",
                        actor->name, weapon_spec(wid).name);
            } else {
                // No inventory room; release the lock rather than fake-own
                // the artifact with no inventory footprint.
                res_release(gs, gid, wid);
                shm_log(gs, "[ACQ] %s couldn't fit %s in inventory — lock released",
                        actor->name, weapon_spec(wid).name);
            }
        } else {
            shm_log(gs, "[ACQ] %s WAITING for %s",
                    actor->name, weapon_spec(wid).name);
        }
        break;
    }
    case ACT_RELEASE: {
        int ai = tgt;
        if (ai < 0 || ai >= NUM_ARTIFACTS) break;
        int wid = gs->artifacts[ai].weapon_id;
        int gid = entity_global_id(actor->is_player, actor->local_id);
        if (gs->artifacts[ai].held_by_global == gid) {
            // Evict the artifact's instance from inventory too.
            for (int i = 0; i < INVENTORY_SIZE; ++i) {
                if (actor->inv_head[i] && actor->inv_slot[i] == wid) {
                    inv_clear_instance(actor, actor->inv_inst[i]);
                    break;
                }
            }
            res_release(gs, gid, wid);
            shm_log(gs, "[REL] %s released %s",
                    actor->name, weapon_spec(wid).name);
        }
        break;
    }
    default:
        actor->stamina = actor->max_stamina / 2;
        shm_log(gs, "[?] %s submitted unknown action %d", actor->name, action);
        pthread_mutex_unlock(&gs->state_mutex);
        return;
    }

    pthread_mutex_unlock(&gs->state_mutex);
}

// ---------- Deadlock detection ----------
void *deadlock_thread(void *arg) {
    GameState *gs = static_cast<GameState *>(arg);
    while (!G_shutdown) {
        // Optimization: lockless check for any waiters before doing expensive scans.
        bool any_waiters = false;
        for (int i = 0; i < NUM_ARTIFACTS; ++i) {
            if (gs->artifacts[i].waiter_count > 0) { any_waiters = true; break; }
        }

        if (any_waiters) {
            // Lock order: state then resource to match arbiter's apply_action path.
            pthread_mutex_lock(&gs->state_mutex);
            pthread_mutex_lock(&gs->resource_mutex);

            int victim = res_find_deadlock_victim(gs);
            if (victim >= 0) {
                Entity *ve = entity_by_global(gs, victim);
                char vname[NAME_LEN] = "?";
                if (ve) strncpy(vname, ve->name, NAME_LEN - 1);

                // 1. Force release victim's artifacts and scrub from all waiter lists.
                int released_wids[NUM_ARTIFACTS];
                int n_rel = 0;
                for (int ai = 0; ai < NUM_ARTIFACTS; ++ai) {
                    ArtifactSlot &as = gs->artifacts[ai];
                    if (as.held_by_global == victim) {
                        as.held_by_global = -1;
                        released_wids[n_rel++] = as.weapon_id;
                    }
                    int n = 0;
                    for (int k = 0; k < as.waiter_count; ++k)
                        if (as.waiters[k] != victim) as.waiters[n++] = as.waiters[k];
                    as.waiter_count = n;
                }

                // 2. Clear instances from victim's inventory.
                if (ve) {
                    for (int i = 0; i < INVENTORY_SIZE; ++i) {
                        int wid = ve->inv_slot[i];
                        if (ve->inv_head[i] && (wid == W_SOLAR_CORE || 
                            wid == W_LUNAR_BLADE || wid == W_ECLIPSE_RELIC)) {
                            inv_clear_instance(ve, ve->inv_inst[i]);
                        }
                    }
                }

                shm_log(gs, "[DEADLOCK] Circular wait broken — forced %s to release", vname);

                // 3. UNBLOCK: Grant released artifacts to the first waiter who can fit them.
                for (int i = 0; i < n_rel; ++i) {
                    int wid = released_wids[i];
                    int ai = artifact_index(gs, wid);
                    ArtifactSlot &as = gs->artifacts[ai];
                    if (as.waiter_count > 0) {
                        int winner_gid = as.waiters[0];
                        Entity *we = entity_by_global(gs, winner_gid);
                        int inst;
                        // Attempt immediate grant.
                        if (we && inv_add_weapon(we, wid, &inst)) {
                            as.held_by_global = winner_gid;
                            // Shift waiter list.
                            for (int k = 0; k < as.waiter_count - 1; ++k)
                                as.waiters[k] = as.waiters[k+1];
                            as.waiter_count--;
                            shm_log(gs, "[DEADLOCK] Unblocked %s -> granted %s",
                                    we->name, weapon_spec(wid).name);
                        }
                    }
                }
            }

            pthread_mutex_unlock(&gs->resource_mutex);
            pthread_mutex_unlock(&gs->state_mutex);
        }

        struct timespec ts { 0, 500'000'000 };
        nanosleep(&ts, nullptr);
    }
    return nullptr;
}

// ---------- Launch child processes ----------
std::string G_exe_dir;

pid_t launch_child(const char *name) {
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }
    if (pid == 0) {
        std::string candidates[] = {
            G_exe_dir + "/" + name,
            std::string("./build/") + name,
            std::string("./") + name,
        };
        for (const auto &path : candidates) {
            execl(path.c_str(), name, (char *)nullptr);
            // ENOENT → try next
        }
        fprintf(stderr, "[arbiter] could not exec %s from any candidate path\n", name);
        _exit(127);
    }
    return pid;
}

} // namespace

int main(int argc, char **argv) {
    int seed = 240673;            // default roll-number digits
    int num_players = -1;

    // Resolve the directory this binary lives in so we can locate sibling
    // executables (hip, asp) regardless of the caller's cwd.
    {
        std::string argv0 = argv[0] ? argv[0] : "./arbiter";
        auto slash = argv0.find_last_of('/');
        G_exe_dir = (slash == std::string::npos) ? std::string(".")
                                                 : argv0.substr(0, slash);
    }

    bool demo = false;
    bool multiplayer = false;
    int demo_turns = 30;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--seed" && i + 1 < argc)        seed = std::atoi(argv[++i]);
        else if (a == "--players" && i + 1 < argc) num_players = std::atoi(argv[++i]);
        else if (a == "--demo") demo = true;
        else if (a == "--demo-turns" && i + 1 < argc) demo_turns = std::atoi(argv[++i]);
        else if (a == "--multiplayer") multiplayer = true;
    }

    if (demo && num_players < 1) num_players = 2;  // default 2-player demo
    if (multiplayer && num_players < 2) num_players = 2;  // MP implies >=2 humans
    if (multiplayer && demo) {
        fprintf(stderr, "[arbiter] --multiplayer is incompatible with --demo; ignoring --demo\n");
        demo = false;
    }

    if (num_players < 1 || num_players > MAX_PLAYERS) {
        fprintf(stderr, "Select party size [1-%d]: ", MAX_PLAYERS);
        fflush(stderr);
        char buf[16];
        if (fgets(buf, sizeof(buf), stdin)) num_players = std::atoi(buf);
        if (num_players < 1 || num_players > MAX_PLAYERS) num_players = 2;
    }

    G_rng = (unsigned)seed;
    if (G_rng == 0) G_rng = 1;

    G_trace = fopen("chrono_rift_trace.csv", "w");
    if (G_trace) {
        fprintf(G_trace, "t_ns,event,entity,detail\n");
    }

    // Pre-clean any stale shm from a previous run.
    shm_destroy();

    GameState *gs = shm_open_gamestate(/*create=*/true);
    if (!gs) return 1;
    G_gs = gs;

    init_game_state(gs, seed, num_players);
    gs->demo_mode = demo ? 1 : 0;
    gs->demo_max_turns = demo_turns;
    gs->multiplayer_mode = multiplayer ? 1 : 0;
    for (int i = 0; i < MAX_PLAYERS; ++i) { gs->joined[i] = 0; gs->hip_pids[i] = 0; }
    install_signals();

    fprintf(stderr, "[arbiter] pid=%d seed=%d players=%d enemies=%d%s\n",
            getpid(), seed, num_players, gs->num_enemies,
            multiplayer ? " — MULTIPLAYER MODE" : " — launching hip/asp");

    // Launch asp first so it's ready to receive stun signals.
    pid_t asp_pid = launch_child("asp");
    gs->asp_pid = asp_pid;

    pid_t hip_pid = 0;
    if (!multiplayer) {
        hip_pid = launch_child("hip");
        gs->hip_pid = hip_pid;
    } else {
        // In MP we stay in PHASE_SETUP until every active slot has joined.
        fprintf(stderr,
            "[arbiter] waiting for %d hip clients to join. Run in separate terminals:\n",
            num_players);
        for (int i = 0; i < num_players; ++i) {
            fprintf(stderr, "    ./build/hip --join %d\n", i);
        }
        while (!G_shutdown) {
            bool all = true;
            for (int i = 0; i < num_players; ++i) {
                if (gs->players[i].active && !gs->joined[i]) { all = false; break; }
            }
            if (all) break;
            struct timespec t { 0, 100'000'000 }; nanosleep(&t, nullptr);
        }
        fprintf(stderr, "[arbiter] all hip clients joined — starting game\n");
    }

    gs->phase = PHASE_RUNNING;
    shm_log(gs, "Game started. seed=%d players=%d enemies=%d%s",
            seed, num_players, gs->num_enemies,
            multiplayer ? " [MULTIPLAYER]" : "");

    // Deadlock-detection background thread
    pthread_t dl_tid;
    pthread_create(&dl_tid, nullptr, deadlock_thread, gs);

    // Main scheduler loop runs in this thread.
    scheduler_loop(gs);

    // Shutdown: mark phase (if not already), tear down children.
    pthread_mutex_lock(&gs->state_mutex);
    if (gs->phase == PHASE_RUNNING) gs->phase = PHASE_QUIT;
    int final_phase = gs->phase;
    pthread_mutex_unlock(&gs->state_mutex);

    // Wake all waiting threads so they can exit.
    for (int i = 0; i < MAX_PLAYERS; ++i) sem_post(&gs->players[i].turn_sem);
    for (int i = 0; i < MAX_ENEMIES; ++i) sem_post(&gs->enemies[i].turn_sem);

    if (asp_pid > 0) { kill(asp_pid, SIGCONT); kill(asp_pid, SIGTERM); }
    if (hip_pid > 0) kill(hip_pid, SIGTERM);
    // In MP the arbiter didn't fork the hip processes, but we know their pids
    // from the join handshake — signal each so they can tear down cleanly.
    if (multiplayer) {
        for (int i = 0; i < MAX_PLAYERS; ++i)
            if (gs->hip_pids[i] > 0) kill(gs->hip_pids[i], SIGTERM);
    }

    pthread_join(dl_tid, nullptr);

    waitpid(asp_pid, nullptr, 0);
    if (hip_pid > 0) waitpid(hip_pid, nullptr, 0);
    // MP hips are children of the user's shell, not us — nothing to waitpid on.

    fprintf(stderr, "[arbiter] game ended with phase=%d\n", final_phase);

    // Turnaround-time summary for the report.
    FILE *sum = fopen("chrono_rift_summary.txt", "w");
    auto report_entity = [&](FILE *f, const Entity &e) {
        if (!e.active) return;
        long long avg_wait = e.turns_taken ? e.total_wait_ns  / e.turns_taken : 0;
        long long avg_burst = e.turns_taken ? e.total_burst_ns / e.turns_taken : 0;
        fprintf(f,
            "%-6s  turns=%-3d  avg_wait_ms=%-6.2f  avg_burst_ms=%-6.2f  "
            "total_wait_ms=%-8.2f  total_burst_ms=%-8.2f\n",
            e.name, e.turns_taken,
            avg_wait / 1e6, avg_burst / 1e6,
            e.total_wait_ns / 1e6, e.total_burst_ns / 1e6);
    };
    FILE *dst[] = { stderr, sum };
    for (FILE *f : dst) {
        if (!f) continue;
        fprintf(f, "\n=== Chrono Rift turnaround summary ===\n");
        fprintf(f, "phase=%d seed=%d players=%d enemies=%d kills=%d\n",
                final_phase, gs->seed, gs->num_players, gs->num_enemies,
                gs->enemies_killed);
        for (int i = 0; i < MAX_PLAYERS; ++i) report_entity(f, gs->players[i]);
        for (int i = 0; i < MAX_ENEMIES; ++i) report_entity(f, gs->enemies[i]);
    }
    if (sum) fclose(sum);
    if (G_trace) { fclose(G_trace); G_trace = nullptr; }

    // Dump the in-memory log buffer to a file so post-mortem analysis can
    // audit every event (drops, deaths, waves, deadlocks, ultimates, ...).
    FILE *lf = fopen("chrono_rift_log.txt", "w");
    if (lf) {
        pthread_mutex_lock(&gs->log_mutex);
        for (int i = 0; i < gs->log_count; ++i) {
            int idx = (gs->log_head + i) % LOG_CAPACITY;
            fprintf(lf, "%s\n", gs->log[idx].msg);
        }
        pthread_mutex_unlock(&gs->log_mutex);
        fclose(lf);
    }

    shm_destroy();
    return 0;
}
