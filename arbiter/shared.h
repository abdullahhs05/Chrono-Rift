// shared.h - All shared types, constants, and the shared memory layout
// Included by all three processes (arbiter, hip, asp)

#pragma once

#include <pthread.h>
#include <semaphore.h>
#include <sys/types.h>
#include <stdint.h>
#include <time.h>

// ---------- Game Constants ----------
#define SHM_NAME         "/chrono_rift_shm"

#define MAX_PLAYERS      4
#define MAX_ENEMIES      9
#define INVENTORY_SIZE   20
#define LTS_SIZE         32
#define NUM_ARTIFACTS    3        // Solar Core, Lunar Blade, Eclipse Relic
#define LOG_CAPACITY     128
#define LOG_MSG_LEN      160
#define NAME_LEN         16

#define TICK_MS          1000     // stamina recharges every 1 second
#define NPC_TURN_TIMEOUT_SEC 3
#define STUN_DURATION_SEC    3
#define ULTIMATE_PAUSE_SEC   10

#define KILL_GOAL        10       // enemies to kill for victory
#define DROP_PICKUP_WINDOW_SEC 5  // seconds to pick up a dropped weapon
#define MAX_PENDING_DROPS  8

// ---------- Enums ----------
enum GamePhase {
    PHASE_SETUP   = 0,
    PHASE_RUNNING = 1,
    PHASE_WIN     = 2,
    PHASE_LOSE    = 3,
    PHASE_QUIT    = 4
};

enum ActionType {
    ACT_NONE       = 0,
    ACT_STRIKE     = 1,
    ACT_EXHAUST    = 2,
    ACT_USE_WEAPON = 3,
    ACT_SWAP_IN    = 4,
    ACT_HEAL       = 5,
    ACT_SKIP       = 6,
    ACT_ULTIMATE   = 7,
    ACT_PICKUP     = 8,
    ACT_DECLINE    = 9,
    ACT_ACQUIRE    = 10,
    ACT_RELEASE    = 11
};

enum WeaponId {
    W_NONE           = 0,
    W_SOLAR_CORE     = 1,
    W_LUNAR_BLADE    = 2,
    W_IRON_HALBERD   = 3,
    W_VENOM_DAGGER   = 4,
    W_THUNDERSTAFF   = 5,
    W_OBSIDIAN_AXE   = 6,
    W_FROSTBOW       = 7,
    W_SPLINTER_STICK = 8,
    W_ECLIPSE_RELIC  = 9,
    W_COUNT
};

struct WeaponSpec {
    const char *name;
    int slot_size;
    int damage;
};

// Weapon stats table
inline const WeaponSpec &weapon_spec(int id) {
    static const WeaponSpec table[W_COUNT] = {
        {"-",              0,  0},
        {"Solar Core",    10, 95},
        {"Lunar Blade",   10, 90},
        {"Iron Halberd",   7, 55},
        {"Venom Dagger",   4, 30},
        {"Thunderstaff",   6, 50},
        {"Obsidian Axe",   5, 45},
        {"Frostbow",       6, 48},
        {"Splinter Stick", 2, 12},
        {"Eclipse Relic",  5, 70}
    };
    if (id < 0 || id >= W_COUNT) id = 0;
    return table[id];
}

// ---------- Entity ----------
struct Entity {
    int  active;
    int  is_player;
    int  local_id;
    char name[NAME_LEN];

    int  alive;
    int  hp;
    int  max_hp;
    int  damage;
    int  speed;          // stamina gained per tick
    int  stamina;
    int  max_stamina;

    // Stun state
    int       stunned;
    time_t    stun_until;

    // PID of the process hosting this entity's thread
    pid_t     host_pid;

    // Inventory: contiguous slot allocation
    int  inv_slot[INVENTORY_SIZE];   // weapon ID per slot (W_NONE if empty)
    int  inv_inst[INVENTORY_SIZE];   // instance ID (same across a weapon's slots)
    int  inv_head[INVENTORY_SIZE];   // 1 = first slot of an instance
    int  next_inst_id;

    // Long-term storage (backup inventory)
    int  lts[LTS_SIZE];
    int  lts_count;

    // Turn semaphores (pshared between processes)
    sem_t turn_sem;         // arbiter posts this when it's our turn
    int  pending_action;
    int  action_target;
    int  action_param;
    sem_t action_ready;     // entity posts this when action is chosen

    // Stats for turnaround analysis
    int  turns_taken;
    long long total_wait_ns;
    long long total_burst_ns;
    long long last_full_at_ns;
    long long last_turn_start_ns;
};

// ---------- Artifacts ----------
struct ArtifactSlot {
    int  weapon_id;
    int  present;            // Eclipse Relic starts absent, appears later
    int  held_by_global;     // -1 = free, else global entity ID
    int  waiter_count;
    int  waiters[MAX_PLAYERS + MAX_ENEMIES];
};

// ---------- Log ----------
struct LogEntry {
    char msg[LOG_MSG_LEN];
};

// ---------- Shared Game State (lives in shared memory) ----------
struct GameState {
    // Mutexes (all pshared for cross-process access)
    pthread_mutex_t state_mutex;
    pthread_mutex_t resource_mutex;
    pthread_mutex_t log_mutex;

    // Game config
    int   seed;
    int   phase;
    int   num_players;
    int   num_enemies;
    int   enemies_killed;
    int   demo_mode;
    int   demo_max_turns;

    // Multiplayer mode
    int   multiplayer_mode;
    int   joined[MAX_PLAYERS];
    pid_t hip_pids[MAX_PLAYERS];

    // Process IDs
    pid_t arbiter_pid;
    pid_t hip_pid;
    pid_t asp_pid;

    // Current turn
    int   active_global;     // which entity is acting (-1 = nobody)

    // All entities
    Entity players[MAX_PLAYERS];
    Entity enemies[MAX_ENEMIES];

    // Artifact table
    ArtifactSlot artifacts[NUM_ARTIFACTS];

    // Weapon drops from dead enemies
    struct PendingDrop {
        int    weapon;
        int    open;
        time_t deadline;
    } pending_drops[MAX_PENDING_DROPS];

    // Wave tracking
    int total_enemies_spawned;
    time_t last_wave_announce;

    // Ultimate ability state
    int   ultimate_active;
    time_t ultimate_until;

    // Event log ring buffer
    LogEntry log[LOG_CAPACITY];
    int   log_head;
    int   log_count;
};

// ---------- Global ID helpers ----------
// Players = [0, MAX_PLAYERS), Enemies = [MAX_PLAYERS, MAX_PLAYERS+MAX_ENEMIES)
inline int entity_global_id(int is_player, int local_id) {
    return is_player ? local_id : (MAX_PLAYERS + local_id);
}
inline int global_is_player(int g) { return g < MAX_PLAYERS; }
inline int global_local_id(int g)  { return global_is_player(g) ? g : (g - MAX_PLAYERS); }
