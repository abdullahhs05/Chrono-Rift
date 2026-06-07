// hip.cpp - Human Interfacing Process (game UI and player input)
// Runs the SFML window, renders the game state, and handles
// keyboard input for player turns.

#include "../arbiter/shared.h"
#include "../arbiter/shm_util.h"
#include "../arbiter/inventory.h"
#include "assets.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cmath>
#include <unistd.h>
#include <pthread.h>
#include <queue>
#include <string>
#include <vector>
#include <libgen.h>
#include <sys/stat.h>
#include <limits.h>
#include <atomic>

#include <SFML/Graphics.hpp>
#include <SFML/Window.hpp>

namespace {

// ---------- Globals ----------
GameState           *G_gs = nullptr;
volatile sig_atomic_t G_shutdown = 0;
std::string           G_font_path;
time_t                G_game_start_time = 0;

pthread_t G_player_threads[MAX_PLAYERS];
int       G_player_ready[MAX_PLAYERS] = {0};

// Per-player keyboard queues. SFML events route to the active player only.
std::queue<int> G_key_queue[MAX_PLAYERS];
pthread_mutex_t G_key_mutex[MAX_PLAYERS];
pthread_cond_t  G_key_cv[MAX_PLAYERS];

// Prompt state (read by the renderer from snapshot indirectly via these
// globals; small enough that direct reads with a short mutex are fine).
pthread_mutex_t G_prompt_mutex;
std::string     G_prompt_label;
std::string     G_prompt_input;
int             G_prompt_active  = 0;
int             G_prompt_player  = -1;

// Animation clock (single, shared by all draw helpers).
sf::Clock G_anim_clock;

// Inventory overlay toggle (Tab key).
int G_show_inventory = 0;

// ---------- Sprite assets (loaded once at HIP startup) ----------
SpriteAnim G_player_sprite[MAX_PLAYERS];
SpriteAnim G_enemy_sprite [MAX_ENEMIES];
sf::Clock  G_sprite_clock;       // dt source for SpriteAnim::update()
bool       G_sprites_loaded = false;

void load_all_sprites() {
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        G_player_sprite[i].frame_time = 0.10f;
        G_player_sprite[i].load(player_sprite_dir(i));
    }
    for (int i = 0; i < MAX_ENEMIES; ++i) {
        G_enemy_sprite[i].frame_time = 0.12f;
        G_enemy_sprite[i].load(enemy_sprite_dir(i), enemy_sprite_prefix(i));
    }
    G_sprites_loaded = true;
}

void update_all_sprites() {
    float dt = G_sprite_clock.restart().asSeconds();
    for (int i = 0; i < MAX_PLAYERS; ++i) G_player_sprite[i].update(dt);
    for (int i = 0; i < MAX_ENEMIES; ++i) G_enemy_sprite [i].update(dt);
}

// ---------- Color palette: "Void Tactical" ----------
namespace Pal {
    const sf::Color BG       (0x0A, 0x0C, 0x10);
    const sf::Color BG_DEEP  (0x08, 0x0A, 0x0F);
    const sf::Color PANEL    (0x10, 0x14, 0x1C);
    const sf::Color BORDER   (0x1E, 0x28, 0x40);
    const sf::Color CYAN     (0x00, 0xD4, 0xFF);
    const sf::Color AMBER    (0xFF, 0xB7, 0x00);
    const sf::Color CRIMSON  (0xFF, 0x33, 0x55);
    const sf::Color VIOLET   (0x9B, 0x59, 0xFF);
    const sf::Color TEXT     (0xE8, 0xEA, 0xF0);
    const sf::Color TEXT2    (0x6B, 0x7A, 0x99);
    const sf::Color TEXTDIM  (0x2D, 0x35, 0x50);
    const sf::Color HP_GREEN (0x00, 0xE8, 0x7A);
    const sf::Color HP_DARK  (0x00, 0x9F, 0x55);
    const sf::Color STUN_RED (0xFF, 0x22, 0x44);
    const sf::Color DEAD_GREY(0x3A, 0x3F, 0x52);
    const sf::Color BAR_BG   (0x0D, 0x10, 0x20);
}

// ---------- Snapshot (double-buffered) ----------
struct LogSnap { char msg[LOG_MSG_LEN]; };

struct SnapshotState {
    int seed, num_players, num_enemies, enemies_killed;
    int total_enemies_spawned;
    int phase, active_global, ultimate_active;
    int multiplayer_mode;
    time_t ultimate_until, last_wave_announce;
    Entity players[MAX_PLAYERS];
    Entity enemies[MAX_ENEMIES];
    ArtifactSlot artifacts[NUM_ARTIFACTS];
    char artifact_holder_name[NUM_ARTIFACTS][NAME_LEN];
    LogSnap log_buf[LOG_CAPACITY];
    int log_count;
    int open_drops;
    int drop_weapons[MAX_PENDING_DROPS];   // weapon IDs of open drops
    time_t drop_deadlines[MAX_PENDING_DROPS]; // deadline per drop
    int active_player_idx;   // -1 unless an alive player is active
    bool valid;
};

SnapshotState     G_snap[2];
std::atomic<int>  G_snap_front{0};

void build_snapshot(GameState *gs, SnapshotState &s) {
    pthread_mutex_lock(&gs->state_mutex);
    s.seed = gs->seed;
    s.num_players = gs->num_players;
    s.num_enemies = gs->num_enemies;
    s.enemies_killed = gs->enemies_killed;
    s.total_enemies_spawned = gs->total_enemies_spawned;
    s.phase = gs->phase;
    s.active_global = gs->active_global;
    s.ultimate_active = gs->ultimate_active;
    s.ultimate_until = gs->ultimate_until;
    s.multiplayer_mode = gs->multiplayer_mode;
    s.last_wave_announce = gs->last_wave_announce;
    // Copy Entity data field-by-field, skipping sem_t turn_sem / action_ready.
    // Copying live sem_t objects is implementation-defined per POSIX; even
    // though the snapshot never waits/posts on them, we do the principled
    // thing and only duplicate the scalar fields the renderer actually uses.
    auto copy_entity_scalar = [](Entity &dst, const Entity &src) {
        dst.active = src.active;
        dst.is_player = src.is_player;
        dst.local_id = src.local_id;
        memcpy(dst.name, src.name, NAME_LEN);
        dst.alive = src.alive;
        dst.hp = src.hp;
        dst.max_hp = src.max_hp;
        dst.damage = src.damage;
        dst.speed = src.speed;
        dst.stamina = src.stamina;
        dst.max_stamina = src.max_stamina;
        dst.stunned = src.stunned;
        dst.stun_until = src.stun_until;
        dst.host_pid = src.host_pid;
        memcpy(dst.inv_slot, src.inv_slot, sizeof(dst.inv_slot));
        memcpy(dst.inv_inst, src.inv_inst, sizeof(dst.inv_inst));
        memcpy(dst.inv_head, src.inv_head, sizeof(dst.inv_head));
        dst.next_inst_id = src.next_inst_id;
        memcpy(dst.lts, src.lts, sizeof(dst.lts));
        dst.lts_count = src.lts_count;
        // skip turn_sem (sem_t)
        dst.pending_action = src.pending_action;
        dst.action_target = src.action_target;
        dst.action_param = src.action_param;
        // skip action_ready (sem_t)
        dst.turns_taken = src.turns_taken;
        dst.total_wait_ns = src.total_wait_ns;
        dst.total_burst_ns = src.total_burst_ns;
        dst.last_full_at_ns = src.last_full_at_ns;
        dst.last_turn_start_ns = src.last_turn_start_ns;
    };
    for (int i = 0; i < MAX_PLAYERS; ++i) copy_entity_scalar(s.players[i], gs->players[i]);
    for (int i = 0; i < MAX_ENEMIES; ++i) copy_entity_scalar(s.enemies[i], gs->enemies[i]);
    memcpy(s.artifacts, gs->artifacts, sizeof(s.artifacts));
    for (int i = 0; i < NUM_ARTIFACTS; ++i) {
        s.artifact_holder_name[i][0] = 0;
        int g = s.artifacts[i].held_by_global;
        if (g >= 0) {
            Entity *h = entity_by_global(gs, g);
            if (h) strncpy(s.artifact_holder_name[i], h->name, NAME_LEN - 1);
        }
    }
    s.active_player_idx = (gs->active_global >= 0 && gs->active_global < MAX_PLAYERS)
                          ? gs->active_global : -1;
    s.open_drops = 0;
    for (int i = 0; i < MAX_PENDING_DROPS; ++i) {
        s.drop_weapons[i] = W_NONE;
        s.drop_deadlines[i] = 0;
        if (gs->pending_drops[i].weapon != W_NONE && gs->pending_drops[i].open) {
            s.drop_weapons[s.open_drops] = gs->pending_drops[i].weapon;
            s.drop_deadlines[s.open_drops] = gs->pending_drops[i].deadline;
            s.open_drops++;
        }
    }
    pthread_mutex_unlock(&gs->state_mutex);

    // Lock log_mutex independently. Lock ordering throughout the codebase:
    // state_mutex is acquired BEFORE log_mutex, never the reverse.
    pthread_mutex_lock(&gs->log_mutex);
    s.log_count = gs->log_count;
    for (int i = 0; i < s.log_count; ++i) {
        int idx = (gs->log_head + i) % LOG_CAPACITY;
        memcpy(s.log_buf[i].msg, gs->log[idx].msg, LOG_MSG_LEN);
    }
    pthread_mutex_unlock(&gs->log_mutex);
    s.valid = true;
}

void *snapshot_thread(void *arg) {
    GameState *gs = static_cast<GameState *>(arg);
    while (!G_shutdown) {
        int back = !G_snap_front.load(std::memory_order_relaxed);
        build_snapshot(gs, G_snap[back]);
        G_snap_front.store(back, std::memory_order_release);
        // Exit promptly when the game ends so main can join us.
        if (gs->phase == PHASE_WIN || gs->phase == PHASE_LOSE ||
            gs->phase == PHASE_QUIT) break;
        struct timespec t { 0, 33'000'000 };  // ~30 fps
        nanosleep(&t, nullptr);
    }
    return nullptr;
}

// ---------- Signal handlers ----------
void on_sigusr2(int) {
    static thread_local volatile sig_atomic_t in_stun = 0;
    if (in_stun) return;
    in_stun = 1;
    time_t deadline = time(nullptr) + STUN_DURATION_SEC;
    while (time(nullptr) < deadline) {
        struct timespec ts { 0, 100'000'000 };
        nanosleep(&ts, nullptr);
    }
    in_stun = 0;
}

void on_sigterm(int) { G_shutdown = 1; }

void on_sigusr1(int, siginfo_t *info, void *) {
    int idx = info->si_value.sival_int;
    if (idx < 0 || idx >= MAX_PLAYERS) return;
    if (!G_player_ready[idx]) return;
    pthread_kill(G_player_threads[idx], SIGUSR2);
}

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

// ---------- Drawing primitives ----------
sf::Text mkText(sf::Font &f, const std::string &s, unsigned size,
                sf::Color c, float x, float y, bool bold = false) {
    sf::Text t;
    t.setFont(f);
    t.setCharacterSize(size);
    t.setFillColor(c);
    t.setString(s);
    t.setPosition(x, y);
    if (bold) t.setStyle(sf::Text::Bold);
    return t;
}

void drawRect(sf::RenderWindow &w, float x, float y, float ww, float hh,
              sf::Color fill, sf::Color outline = sf::Color::Transparent,
              float thickness = 0) {
    sf::RectangleShape r({ww, hh});
    r.setPosition(x, y);
    r.setFillColor(fill);
    if (thickness > 0) {
        r.setOutlineColor(outline);
        r.setOutlineThickness(thickness);
    }
    w.draw(r);
}

// 0..1 pulsing alpha at given Hz.
sf::Uint8 pulseAlpha(float hz, sf::Uint8 lo = 120, sf::Uint8 hi = 255) {
    float t = G_anim_clock.getElapsedTime().asSeconds();
    float v = 0.5f + 0.5f * std::sin(t * hz * 6.2831853f);
    return (sf::Uint8)(lo + v * (hi - lo));
}

// Draw a horizontal bar (HP / stamina).
void drawBar(sf::RenderWindow &w, float x, float y, float ww, float hh,
             int cur, int mx, sf::Color fill, sf::Color fillRight) {
    drawRect(w, x, y, ww, hh, Pal::BAR_BG, Pal::BORDER, 1);
    if (mx <= 0) return;
    float pct = (float)cur / mx;
    if (pct < 0) pct = 0;
    if (pct > 1) pct = 1;
    float full = pct * (ww - 2);
    if (full > 0) {
        // Fake gradient: left 60% bright, right 40% dark.
        float split = 0.6f * full;
        drawRect(w, x + 1, y + 1, split, hh - 2, fill);
        if (full > split)
            drawRect(w, x + 1 + split, y + 1, full - split, hh - 2, fillRight);
    }
}

void drawSegmentedBar(sf::RenderWindow &w, float x, float y, float ww, float hh,
                      int cur, int mx, sf::Color fill, int segs = 10) {
    drawBar(w, x, y, ww, hh, cur, mx, fill, fill);
    for (int i = 1; i < segs; ++i) {
        float sx = x + (ww * i) / segs;
        drawRect(w, sx, y + 1, 1, hh - 2, Pal::BORDER);
    }
}

// Hexagon (point-up).
sf::ConvexShape mkHex(float cx, float cy, float r) {
    sf::ConvexShape h(6);
    for (int i = 0; i < 6; ++i) {
        float a = (i * 60.f - 90.f) * 3.14159265f / 180.f;
        h.setPoint(i, sf::Vector2f(cx + r * std::cos(a), cy + r * std::sin(a)));
    }
    return h;
}

// ---------- Per-section drawers ----------
void drawTopBar(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s) {
    drawRect(w, 0, 0, 1280, 40, Pal::BG_DEEP);
    drawRect(w, 0, 39, 1280, 1, Pal::BORDER);

    w.draw(mkText(f, "[ CHRONO RIFT ]", 16, Pal::CYAN, 18, 11, true));
    if (s.multiplayer_mode) {
        drawRect(w, 180, 14, 90, 16, Pal::BORDER, Pal::CYAN, 1);
        w.draw(mkText(f, "MULTIPLAYER", 10, Pal::CYAN, 188, 16, true));
    }

    char hbuf[256];
    snprintf(hbuf, sizeof(hbuf), "SEED: %d   KILLS: %d/%d   PHASE:",
             s.seed, s.enemies_killed, KILL_GOAL);
    w.draw(mkText(f, hbuf, 11, Pal::TEXT2, 460, 14));

    sf::Color phaseCol = Pal::HP_GREEN;
    const char *pname = "RUNNING";
    if (s.phase == PHASE_WIN)  { phaseCol = Pal::AMBER;   pname = "VICTORY"; }
    if (s.phase == PHASE_LOSE) { phaseCol = Pal::CRIMSON; pname = "DEFEATED"; }
    if (s.phase == PHASE_QUIT) { phaseCol = Pal::VIOLET;  pname = "QUIT"; }
    if (s.phase == PHASE_SETUP){ phaseCol = Pal::TEXT2;   pname = "SETUP"; }
    w.draw(mkText(f, pname, 11, phaseCol, 690, 14, true));

    // Right: elapsed time
    time_t now = time(nullptr);
    long elapsed = (G_game_start_time > 0) ? (long)(now - G_game_start_time) : 0;
    char tbuf[32];
    snprintf(tbuf, sizeof(tbuf), "T+%02ld:%02ld:%02ld",
             elapsed / 3600, (elapsed / 60) % 60, elapsed % 60);
    w.draw(mkText(f, tbuf, 11, Pal::TEXT2, 1180, 14));
}

// One entity card. Returns the height it consumed.
float drawEntityCard(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s,
                     const Entity &e, int gid, float x, float y, float ww,
                     bool is_player, float card_h_override = 0) {
    const float CARD_H = card_h_override > 0 ? card_h_override
                                             : (is_player ? 120.f : 96.f);
    bool is_active = (s.active_global == gid);
    sf::Color side = is_player ? Pal::CYAN : Pal::CRIMSON;

    // Card background
    drawRect(w, x, y, ww, CARD_H, Pal::PANEL, Pal::BORDER, 1);

    // Active glow + cyan/red left border
    if (is_active && e.alive) {
        drawRect(w, x, y, 6, CARD_H, sf::Color(side.r, side.g, side.b, 60));
        drawRect(w, x, y, 3, CARD_H, side);
    }

    // ----- Sprite portrait (left side of card) -----
    // Players get a larger portrait (card is 120 tall); enemies stay compact.
    const float PORT_W = is_player ? 64.f : 50.f;
    const float PORT_H = is_player ? 82.f : 60.f;
    const float PORT_X = x + 8;
    const float PORT_Y = y + 24;
    const float CONTENT_X = PORT_X + PORT_W + 8;
    const float CONTENT_W = ww - (PORT_W + 24);
    if (G_sprites_loaded) {
        SpriteAnim *anim = nullptr;
        if (is_player && e.local_id >= 0 && e.local_id < MAX_PLAYERS)
            anim = &G_player_sprite[e.local_id];
        else if (!is_player && e.local_id >= 0 && e.local_id < MAX_ENEMIES)
            anim = &G_enemy_sprite[e.local_id];
        // Active glow ring around portrait
        if (is_active && e.alive) {
            sf::Color glow = side;
            glow.a = pulseAlpha(1.5f, 60, 130);
            drawRect(w, PORT_X - 2, PORT_Y - 2, PORT_W + 4, PORT_H + 4,
                     sf::Color::Transparent, glow, 2);
        }
        // backdrop tile (always drawn so layout looks consistent even if no sprite)
        sf::Color tileBG = sf::Color(side.r, side.g, side.b, e.alive ? 28 : 10);
        sf::Color tileFG = e.alive ? side : Pal::DEAD_GREY;
        drawRect(w, PORT_X, PORT_Y, PORT_W, PORT_H, tileBG, tileFG, 1);
        if (anim && !anim->frames.empty()) {
            float pcx = PORT_X + PORT_W / 2.0f;
            float pcy = PORT_Y + PORT_H / 2.0f;
            float t = G_anim_clock.getElapsedTime().asSeconds();
            float bob = e.stunned ? std::sin(t * 8.0) * 4.0
                                  : std::sin(t * 1.5 + e.local_id * 0.4) * 1.5;
            sf::Color tint = sf::Color::White;
            if (!e.alive)         tint = sf::Color(80, 80, 80, 180);
            else if (e.stunned)   tint = sf::Color(180, 180, 255, 230);
            else if (is_active)   tint = sf::Color(255, 255, 220, 255);
            anim->draw(w, pcx, pcy + bob, PORT_W - 6, PORT_H - 8, tint);
        }
    }

    // Name bar (full width, above the portrait)
    drawRect(w, x + 8, y + 6, ww - 16, 20, Pal::BORDER);
    sf::Color nameCol = e.alive ? Pal::TEXT : Pal::DEAD_GREY;
    // Truncate name so it can't run into the right-side badge zone (~80 px).
    {
        std::string nm = e.name;
        float max_w = ww - 16 - 88;
        sf::Text probe(nm, f, 14);
        probe.setStyle(sf::Text::Bold);
        while (!nm.empty() && probe.getLocalBounds().width > max_w) {
            nm.pop_back();
            probe.setString(nm + "...");
        }
        w.draw(mkText(f, probe.getString().toAnsiString(), 14, nameCol,
                      x + 14, y + 7, true));
    }

    // Status badges (top-right)
    float badgeX = x + ww - 8;
    if (e.stunned) {
        char sb[16]; snprintf(sb, sizeof(sb), "STUN");
        sf::Text t = mkText(f, sb, 9, Pal::STUN_RED, 0, 0, true);
        sf::FloatRect bnd = t.getLocalBounds();
        float bw = bnd.width + 12;
        badgeX -= bw;
        sf::Color bg = sf::Color(Pal::STUN_RED.r, Pal::STUN_RED.g, Pal::STUN_RED.b, 60);
        drawRect(w, badgeX, y + 8, bw, 14, bg, Pal::STUN_RED, 1);
        t.setPosition(badgeX + 6, y + 9);
        w.draw(t);
        badgeX -= 4;
    }
    if (is_active && e.alive) {
        sf::Color bg = sf::Color(Pal::CYAN.r, Pal::CYAN.g, Pal::CYAN.b, pulseAlpha(1.5f, 60, 130));
        const char *txt = "ACTING";
        sf::Text t = mkText(f, txt, 9, Pal::CYAN, 0, 0, true);
        sf::FloatRect bnd = t.getLocalBounds();
        float bw = bnd.width + 12;
        badgeX -= bw;
        drawRect(w, badgeX, y + 8, bw, 14, bg, Pal::CYAN, 1);
        t.setPosition(badgeX + 6, y + 9);
        w.draw(t);
    }

    // HP bar (sprite-aware: starts after portrait)
    float bar_y = y + 30;
    bool low_hp = (e.max_hp > 0 && (float)e.hp / e.max_hp < 0.3f);
    sf::Color hp_col = low_hp ? Pal::CRIMSON : Pal::HP_GREEN;
    sf::Color hp_dark = low_hp ? sf::Color(0xB0, 0x22, 0x40) : Pal::HP_DARK;
    if (low_hp) hp_col.a = pulseAlpha(1.0f, 200, 255);
    float hp_bar_w = CONTENT_W - 48;
    drawBar(w, CONTENT_X, bar_y, hp_bar_w, 10, e.hp, e.max_hp, hp_col, hp_dark);
    char hp_buf[32];
    snprintf(hp_buf, sizeof(hp_buf), "%d/%d", e.hp, e.max_hp);
    w.draw(mkText(f, hp_buf, 9, Pal::TEXT2, CONTENT_X + hp_bar_w + 4, bar_y));

    // STAMINA bar
    float st_y = y + 46;
    w.draw(mkText(f, "STM", 9, Pal::TEXT2, CONTENT_X, st_y - 11));
    float stm_bar_x = CONTENT_X + 28;
    float stm_bar_w = CONTENT_W - 28;
    drawSegmentedBar(w, stm_bar_x, st_y, stm_bar_w, 8, e.stamina, e.max_stamina,
                     Pal::AMBER, 10);
    if (e.stamina >= e.max_stamina) {
        sf::Color flash(255, 255, 255, pulseAlpha(2.5f, 0, 200));
        drawRect(w, stm_bar_x, st_y, stm_bar_w, 8, flash);
    }

    // Stats row
    char st_buf[64];
    snprintf(st_buf, sizeof(st_buf), "SPD %d  DMG %d  T:%d",
             e.speed, e.damage, e.turns_taken);
    w.draw(mkText(f, st_buf, 10, Pal::TEXTDIM, CONTENT_X, y + 60));

    // Inventory slots (players only): 20 tiny squares — placed beneath stats
    // Card is 120 tall for players so we anchor the row near the bottom.
    if (is_player) {
        float sx = CONTENT_X;
        float sy = y + CARD_H - 16;
        w.draw(mkText(f, "INV", 8, Pal::TEXTDIM, CONTENT_X - 22, sy - 2));
        for (int i = 0; i < INVENTORY_SIZE; ++i) {
            int wid = e.inv_slot[i];
            sf::Color c = Pal::BORDER;
            if (wid != W_NONE && e.inv_head[i]) {
                if (wid == W_SOLAR_CORE || wid == W_LUNAR_BLADE ||
                    wid == W_ECLIPSE_RELIC) c = Pal::VIOLET;
                else c = Pal::AMBER;
            } else if (wid != W_NONE) {
                c = sf::Color(c.r, c.g, c.b, 180);
            }
            drawRect(w, sx + i * 5.5f, sy, 4, 4, c);
        }
    }

    // Dead overlay
    if (!e.alive) {
        drawRect(w, x, y, ww, CARD_H, sf::Color(Pal::BG.r, Pal::BG.g, Pal::BG.b, 180));
        sf::Text dt = mkText(f, "[ELIMINATED]", 11, Pal::DEAD_GREY,
                             x + ww/2 - 40, y + CARD_H/2 - 8, true);
        w.draw(dt);
    }
    return CARD_H + 8;
}

void drawPlayerPanel(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s) {
    // Panel 300 wide
    drawRect(w, 0, 40, 300, 600, Pal::PANEL);
    drawRect(w, 299, 40, 1, 600, Pal::BORDER);
    // Header strip
    drawRect(w, 0, 40, 300, 32, Pal::BG_DEEP);
    drawRect(w, 0, 71, 300, 1, Pal::BORDER);
    w.draw(mkText(f, "// PLAYERS", 12, Pal::CYAN, 16, 52, true));

    // Card area starts y=84. card x=8, w=284, h=120, gap=8 → 4*(120+8)=512 ≤ 568
    float y = 84;
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        const Entity &p = s.players[i];
        if (!p.active) continue;
        if (y + 120 > 636) break;
        y += drawEntityCard(w, f, s, p, entity_global_id(1, i), 8, y, 284, true);
    }
}

void drawEnemyPanel(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s) {
    // Panel 300 wide at x=980
    drawRect(w, 980, 40, 300, 600, Pal::BG_DEEP);
    drawRect(w, 980, 40, 1, 600, Pal::BORDER);
    // Header strip
    drawRect(w, 980, 40, 300, 32, Pal::PANEL);
    drawRect(w, 980, 71, 300, 1, Pal::BORDER);
    w.draw(mkText(f, "// ENEMIES", 12, Pal::CRIMSON, 996, 52, true));

    // Right-aligned alive/spawned indicator inside header strip
    char hdr[64];
    int alive = 0;
    for (int i = 0; i < MAX_ENEMIES; ++i)
        if (s.enemies[i].active && s.enemies[i].alive) alive++;
    snprintf(hdr, sizeof(hdr), "ALIVE %d / %d", alive, s.total_enemies_spawned);
    sf::Text ht = mkText(f, hdr, 9, Pal::TEXT2, 0, 0);
    sf::FloatRect hb = ht.getLocalBounds();
    ht.setPosition(980 + 300 - hb.width - 8, 56);
    w.draw(ht);

    // Card area: x=988, w=284, h=96, gap=8. y starts 84.
    float y = 84;
    int shown = 0;
    int total_active = 0;
    for (int i = 0; i < MAX_ENEMIES; ++i)
        if (s.enemies[i].active) total_active++;
    for (int i = 0; i < MAX_ENEMIES; ++i) {
        const Entity &e = s.enemies[i];
        if (!e.active) continue;
        if (y + 96 > 636) break;
        y += drawEntityCard(w, f, s, e, entity_global_id(0, i), 988, y, 284, false);
        shown++;
    }
    int more = total_active - shown;
    if (more > 0) {
        char mb[24]; snprintf(mb, sizeof(mb), "+%d more...", more);
        w.draw(mkText(f, mb, 10, Pal::TEXT2, 996, 624));
    }
}

void drawTurnTimeline(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s,
                      float x, float y, float ww) {
    // Build list: alive, active entities, sorted by ETA-to-full (max-stam - cur)/speed.
    struct Item { const Entity *e; int gid; float eta; sf::Color col; };
    std::vector<Item> items;
    auto consider = [&](const Entity &e, int gid, sf::Color c) {
        if (!e.active || !e.alive) return;
        float eta = (e.speed > 0) ? (float)(e.max_stamina - e.stamina) / e.speed : 1e9;
        if (eta < 0) eta = 0;
        items.push_back({&e, gid, eta, c});
    };
    for (int i = 0; i < MAX_PLAYERS; ++i) consider(s.players[i], entity_global_id(1, i), Pal::CYAN);
    for (int i = 0; i < MAX_ENEMIES; ++i) consider(s.enemies[i], entity_global_id(0, i), Pal::CRIMSON);
    std::sort(items.begin(), items.end(), [](const Item &a, const Item &b){ return a.eta < b.eta; });
    if (items.size() > 8) items.resize(8);

    drawRect(w, x, y, ww, 60, Pal::BG_DEEP, Pal::BORDER, 1);
    w.draw(mkText(f, "TURN ORDER", 10, Pal::TEXT2, x + 8, y + 4));

    float cx = x + 36;
    for (auto &it : items) {
        bool active = (s.active_global == it.gid);
        float r = active ? 17.f : 14.f;
        sf::CircleShape c(r);
        c.setPosition(cx - r, y + 30 - r);
        c.setFillColor(it.col);
        c.setOutlineThickness(active ? 2 : 1);
        c.setOutlineColor(active ? sf::Color::White : Pal::BORDER);
        w.draw(c);

        // Stamina arc as thin progress (use a rectangle below circle).
        float pct = (it.e->max_stamina > 0) ?
                    (float)it.e->stamina / it.e->max_stamina : 0;
        if (pct > 1) pct = 1;
        drawRect(w, cx - r, y + 49, 2 * r * pct, 2, Pal::AMBER);

        // Initial in circle
        char ini[16];
        snprintf(ini, sizeof(ini), "%c%d",
                 it.e->is_player ? 'P' : 'E', it.e->local_id + 1);
        sf::Text t = mkText(f, ini, 10, Pal::BG_DEEP, 0, 0, true);
        sf::FloatRect bnd = t.getLocalBounds();
        t.setPosition(cx - bnd.width / 2 - 1, y + 30 - 8);
        w.draw(t);

        cx += 50;
        if (cx + 30 > x + ww) break;
    }
}

void drawArtifactHexes(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s,
                       float cx, float cy) {
    const char *labels[] = {"SC", "LB", "ER"};
    sf::Color cols[] = {Pal::AMBER, Pal::VIOLET, Pal::CYAN};
    float spacing = 110;
    float startX = cx - spacing;

    for (int i = 0; i < NUM_ARTIFACTS; ++i) {
        float hx = startX + i * spacing;
        const ArtifactSlot &a = s.artifacts[i];

        sf::Color frame = a.present ? cols[i] : Pal::TEXTDIM;
        sf::ConvexShape outer = mkHex(hx, cy, 36);
        outer.setFillColor(sf::Color(frame.r, frame.g, frame.b, 30));
        outer.setOutlineThickness(2);
        outer.setOutlineColor(frame);
        w.draw(outer);

        sf::ConvexShape inner = mkHex(hx, cy, 30);
        inner.setFillColor(Pal::BG_DEEP);
        w.draw(inner);

        // ER pulses if recently revealed.
        if (i == 2 && a.present) {
            sf::ConvexShape glow = mkHex(hx, cy, 42);
            glow.setFillColor(sf::Color(Pal::CYAN.r, Pal::CYAN.g, Pal::CYAN.b,
                                        pulseAlpha(0.8f, 30, 120)));
            w.draw(glow);
        }

        // Label
        sf::Text lab = mkText(f, labels[i], 14, frame, hx - 10, cy - 10, true);
        w.draw(lab);

        // Holder / status
        const char *htxt;
        sf::Color htxt_col = Pal::TEXT2;
        if (!a.present) { htxt = "HIDDEN"; htxt_col = Pal::TEXTDIM; }
        else if (a.held_by_global < 0) { htxt = "FREE"; htxt_col = Pal::HP_GREEN; }
        else { htxt = s.artifact_holder_name[i]; htxt_col = Pal::TEXT; }
        sf::Text ht = mkText(f, htxt, 9, htxt_col, hx - 28, cy + 38);
        sf::FloatRect bnd = ht.getLocalBounds();
        ht.setPosition(hx - bnd.width / 2, cy + 38);
        w.draw(ht);

        char wt[24];
        snprintf(wt, sizeof(wt), "WAITERS:%d", a.waiter_count);
        sf::Text wtxt = mkText(f, wt, 8, Pal::TEXTDIM, 0, cy + 52);
        sf::FloatRect b2 = wtxt.getLocalBounds();
        wtxt.setPosition(hx - b2.width / 2, cy + 52);
        w.draw(wtxt);
    }
}

void drawSpotlight(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s,
                   float cx, float cy) {
    if (s.active_global < 0) return;
    const Entity *act = nullptr;
    bool is_player = (s.active_global < MAX_PLAYERS);
    if (is_player) act = &s.players[s.active_global];
    else           act = &s.enemies[s.active_global - MAX_PLAYERS];
    if (!act) return;

    sf::Color col = is_player ? Pal::CYAN : Pal::CRIMSON;
    float t = G_anim_clock.getElapsedTime().asSeconds();

    // Layered glow rectangles (radial gradient approximation).
    // Centered around (cx, sprite_cy) where sprite_cy = cy - 30.
    float spr_cy = cy - 30;
    int pulse = (int)(8 + 4 * std::sin(t * 1.8f));
    drawRect(w, cx - 220, spr_cy - 130, 440, 260, sf::Color(col.r, col.g, col.b, 8 + pulse));
    drawRect(w, cx - 170, spr_cy - 110, 340, 220, sf::Color(col.r, col.g, col.b, 10 + pulse));
    drawRect(w, cx - 120, spr_cy - 90,  240, 180, sf::Color(col.r, col.g, col.b, 14 + pulse));
    drawRect(w, cx - 80,  spr_cy - 70,  160, 140, sf::Color(col.r, col.g, col.b, 18 + pulse));

    // Decorative side bars
    drawRect(w, 308, cy + 0, 192, 2, Pal::BORDER);
    drawRect(w, 780, cy + 0, 192, 2, Pal::BORDER);

    // ----- Big sprite portrait (center) -----
    if (G_sprites_loaded) {
        SpriteAnim *anim = nullptr;
        if (is_player && act->local_id >= 0 && act->local_id < MAX_PLAYERS)
            anim = &G_player_sprite[act->local_id];
        else if (!is_player && act->local_id >= 0 && act->local_id < MAX_ENEMIES)
            anim = &G_enemy_sprite[act->local_id];
        if (anim && !anim->frames.empty()) {
            float bob = 3.0f * std::sin(t * 1.8f);
            anim->draw(w, cx, spr_cy + bob, 110, 130);
        }
    }

    // Player name (auto-shrink if too wide)
    {
        unsigned size = 28;
        sf::Text big = mkText(f, act->name, size, col, 0, 0, true);
        sf::FloatRect bnd = big.getLocalBounds();
        if (bnd.width > 400) {
            size = 22;
            big = mkText(f, act->name, size, col, 0, 0, true);
            bnd = big.getLocalBounds();
        }
        big.setPosition(cx - bnd.width / 2, cy + 50);
        w.draw(big);
    }

    int npc_active = !is_player;
    const char *sub = npc_active ? "NPC THINKING..." : "AWAITING INPUT...";
    sf::Text st = mkText(f, sub, 13, Pal::TEXT2, 0, cy + 92);
    sf::FloatRect b2 = st.getLocalBounds();
    st.setPosition(cx - b2.width / 2, cy + 92);
    w.draw(st);

    // Three pulsing dots
    for (int i = 0; i < 3; ++i) {
        float a = 0.5f + 0.5f * std::sin(t * 3.0f - i * 0.4f);
        sf::CircleShape dot(4);
        dot.setOrigin(4, 4);
        dot.setPosition(cx - 14 + i * 14, cy + 122);
        dot.setFillColor(sf::Color(col.r, col.g, col.b, (sf::Uint8)(160 + 80 * a)));
        w.draw(dot);
    }
}

void drawUltimateBanner(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s,
                        float bx, float by, float bw, float bh) {
    if (!s.ultimate_active) return;
    drawRect(w, bx, by, bw, bh, sf::Color(Pal::VIOLET.r, Pal::VIOLET.g, Pal::VIOLET.b, 40));

    sf::Color vc = Pal::VIOLET;
    vc.a = pulseAlpha(2.0f, 180, 255);
    sf::Text big = mkText(f, "ULTIMATE ABILITY", 24, vc, 0, 0, true);
    sf::FloatRect bnd = big.getLocalBounds();
    big.setPosition(bx + bw/2 - bnd.width/2, by + bh/2 - 30);
    w.draw(big);

    long rem = s.ultimate_until - time(nullptr);
    if (rem < 0) rem = 0;
    char buf[32]; snprintf(buf, sizeof(buf), "%lds REMAINING", rem);
    sf::Text r = mkText(f, buf, 14, Pal::VIOLET, 0, 0, true);
    sf::FloatRect rb = r.getLocalBounds();
    r.setPosition(bx + bw/2 - rb.width/2, by + bh/2 + 5);
    w.draw(r);

    // Particles drifting upward.
    float t = G_anim_clock.getElapsedTime().asSeconds();
    for (int i = 0; i < 30; ++i) {
        float seed = (i * 73.f);
        float px = bx + std::fmod(seed * 17.3f, bw);
        float py = by + bh - std::fmod(seed * 11.7f + t * 30, bh);
        sf::CircleShape p(2);
        p.setPosition(px, py);
        p.setFillColor(sf::Color(Pal::VIOLET.r, Pal::VIOLET.g, Pal::VIOLET.b, 120));
        w.draw(p);
    }
}

void drawDeadlockWarning(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s,
                         float cx, float cy) {
    int total_waiters = 0;
    int held = 0;
    for (int i = 0; i < NUM_ARTIFACTS; ++i) {
        total_waiters += s.artifacts[i].waiter_count;
        if (s.artifacts[i].held_by_global >= 0) held++;
    }
    if (total_waiters < 2 || held < 2) return;
    sf::Color c = Pal::CRIMSON;
    c.a = pulseAlpha(2.0f, 100, 220);
    sf::Text t = mkText(f, "[!] CONTENTION", 11, c, cx - 50, cy, true);
    w.draw(t);
}

void drawBattleField(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s) {
    // Battlefield: x=300, w=680, y=40, h=600
    drawRect(w, 300, 40, 680, 600, Pal::BG_DEEP);

    drawTurnTimeline(w, f, s, 308, 48, 664);

    // Wave announcement banner — visible for 3s after a wave.
    time_t now = time(nullptr);
    if (s.last_wave_announce > 0 && now - s.last_wave_announce < 3) {
        sf::Color wc = Pal::CRIMSON;
        wc.a = pulseAlpha(2.5f, 160, 255);
        sf::Text wt = mkText(f, "<<< NEW WAVE INCOMING >>>", 18, wc, 0, 120, true);
        sf::FloatRect b = wt.getLocalBounds();
        wt.setPosition(640 - b.width / 2, 120);
        w.draw(wt);
    }

    drawArtifactHexes(w, f, s, 640, 175);
    drawDeadlockWarning(w, f, s, 640, 240);

    // Eclipse Relic hint
    if (s.artifacts[2].present && s.artifacts[2].held_by_global < 0) {
        sf::Color ec = Pal::CYAN;
        ec.a = pulseAlpha(2.0f, 140, 240);
        sf::Text et = mkText(f,
            ">> ECLIPSE RELIC HAS APPEARED — press [A] then 2 to acquire <<",
            14, ec, 0, 150, true);
        sf::FloatRect eb = et.getLocalBounds();
        et.setPosition(640 - eb.width / 2, 150);
        w.draw(et);
    }

    drawSpotlight(w, f, s, 640, 360);

    // Weapon drop banners
    if (s.open_drops > 0) {
        float dy = 260;
        time_t now = time(nullptr);
        for (int i = 0; i < s.open_drops && i < MAX_PENDING_DROPS; ++i) {
            int wid = s.drop_weapons[i];
            if (wid == W_NONE) continue;
            const WeaponSpec &ws = weapon_spec(wid);
            long remaining = s.drop_deadlines[i] - now;
            if (remaining < 0) remaining = 0;

            float bx = 330, bw = 620, bh = 48;
            // Pulsing glow background
            sf::Uint8 pa = pulseAlpha(2.0f, 40, 100);
            drawRect(w, bx, dy, bw, bh,
                     sf::Color(Pal::AMBER.r, Pal::AMBER.g, Pal::AMBER.b, pa),
                     Pal::AMBER, 2);

            // Weapon icon (small diamond)
            float diam_cx = bx + 24, diam_cy = dy + bh / 2;
            sf::ConvexShape diamond(4);
            diamond.setPoint(0, {diam_cx, diam_cy - 10});
            diamond.setPoint(1, {diam_cx + 8, diam_cy});
            diamond.setPoint(2, {diam_cx, diam_cy + 10});
            diamond.setPoint(3, {diam_cx - 8, diam_cy});
            diamond.setFillColor(Pal::AMBER);
            w.draw(diamond);

            // Weapon name
            char nbuf[96];
            snprintf(nbuf, sizeof(nbuf), "WEAPON DROP: %s", ws.name);
            w.draw(mkText(f, nbuf, 16, Pal::AMBER, bx + 44, dy + 4, true));

            // Stats line
            char sbuf[96];
            snprintf(sbuf, sizeof(sbuf), "DMG: %d  |  Slots: %d  |  %lds left  |  Press [Y] to pick up",
                     ws.damage, ws.slot_size, remaining);
            w.draw(mkText(f, sbuf, 11, Pal::TEXT, bx + 44, dy + 26));

            // Countdown bar
            float bar_w = bw - 10;
            float pct = (float)remaining / DROP_PICKUP_WINDOW_SEC;
            if (pct < 0) pct = 0;
            if (pct > 1) pct = 1;
            sf::Color bar_col = (remaining <= 2)
                ? sf::Color(Pal::CRIMSON.r, Pal::CRIMSON.g, Pal::CRIMSON.b, pulseAlpha(3.0f, 150, 255))
                : Pal::AMBER;
            drawRect(w, bx + 5, dy + bh - 4, bar_w, 2, Pal::BORDER);
            drawRect(w, bx + 5, dy + bh - 4, bar_w * pct, 2, bar_col);

            dy += bh + 6;
        }
    }

    drawUltimateBanner(w, f, s, 308, 492, 664, 148);
}

void drawActionBar(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s) {
    drawRect(w, 0, 640, 1280, 80, Pal::PANEL);
    drawRect(w, 0, 640, 1280, 1, Pal::BORDER);

    pthread_mutex_lock(&G_prompt_mutex);
    bool active = G_prompt_active;
    std::string lbl = G_prompt_label;
    std::string inp = G_prompt_input;
    int ppl = G_prompt_player;
    pthread_mutex_unlock(&G_prompt_mutex);

    if (active) {
        char who[32];
        snprintf(who, sizeof(who), "P%d >", ppl + 1);
        w.draw(mkText(f, who, 12, Pal::CYAN, 16, 660, true));
        // Truncate label so it never overflows the left zone (x < 980).
        const float LEFT_ZONE_END = 970;
        const float LBL_X = 60;
        sf::Text probe(lbl, f, 12);
        std::string lbl2 = lbl;
        while (!lbl2.empty() && probe.getLocalBounds().width > LEFT_ZONE_END - LBL_X) {
            lbl2.pop_back();
            probe.setString(lbl2 + "...");
        }
        w.draw(mkText(f, probe.getString().toAnsiString(), 12, Pal::TEXT2, LBL_X, 660));
        w.draw(mkText(f, inp, 14, Pal::TEXT, LBL_X, 685, true));
        // Blinking cursor.
        float t = G_anim_clock.getElapsedTime().asSeconds();
        if (std::fmod(t, 1.0f) < 0.5f) {
            sf::Text cur = mkText(f, inp + "|", 14, Pal::CYAN, LBL_X, 685, true);
            (void)cur.getLocalBounds();
            w.draw(cur);
        }
    } else {
        const char *who = "WAITING";
        if (s.active_global >= 0) {
            const Entity *e = (s.active_global < MAX_PLAYERS)
                              ? &s.players[s.active_global]
                              : &s.enemies[s.active_global - MAX_PLAYERS];
            who = e->name;
        }
        char buf[64];
        snprintf(buf, sizeof(buf), "Waiting for %s...", who);
        sf::Text t = mkText(f, buf, 13, Pal::TEXTDIM, 0, 670);
        sf::FloatRect bnd = t.getLocalBounds();
        t.setPosition(640 - bnd.width / 2, 670);
        w.draw(t);
    }

    // Hotkey hints (right side)
    if (active && s.active_player_idx >= 0) {
        struct Pill { const char *k; const char *t; };
        Pill pills[] = {{"S","Strike"},{"H","Heal"},{"U","Ult"},
                        {"A","Acquire"},{"K","Skip"},{"Q","Quit"}};
        float px = 1270;
        for (int i = (int)(sizeof(pills)/sizeof(pills[0])) - 1; i >= 0; --i) {
            char buf[32];
            snprintf(buf, sizeof(buf), "[%s] %s", pills[i].k, pills[i].t);
            sf::Text t = mkText(f, buf, 10, Pal::TEXT2, 0, 0);
            sf::FloatRect bnd = t.getLocalBounds();
            float bw = bnd.width + 12;
            px -= bw + 4;
            drawRect(w, px, 692, bw, 18, Pal::BORDER, Pal::TEXTDIM, 1);
            t.setPosition(px + 6, 695);
            w.draw(t);
        }
    }
}

sf::Color logColorFor(const std::string &line) {
    if (line.find("[HIT]") == 0 || line.find("[USE]") == 0)   return Pal::AMBER;
    if (line.find("[DEATH]") == 0)                            return Pal::CRIMSON;
    if (line.find("[STUN]") == 0)                             return Pal::STUN_RED;
    if (line.find("[ULT]") == 0)                              return Pal::VIOLET;
    if (line.find("[HEAL]") == 0 || line.find("[PICK]") == 0) return Pal::HP_GREEN;
    if (line.find("[DEADLOCK]") == 0)                         return Pal::CRIMSON;
    if (line.find("[DROP]") == 0)                             return Pal::CYAN;
    if (line.find("[ARTIFACT]") == 0)                         return Pal::VIOLET;
    if (line.find("[WAVE]") == 0)                             return Pal::AMBER;
    if (line.find("[TURN]") == 0)                             return Pal::TEXT2;
    return sf::Color(0x4A, 0x53, 0x70);
}

void drawLogPanel(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s) {
    drawRect(w, 0, 720, 1280, 80, Pal::BG_DEEP);
    drawRect(w, 0, 720, 1280, 1, Pal::BORDER);
    w.draw(mkText(f, "// EVENT LOG", 10, Pal::TEXT2, 14, 724));

    int max_visible = 6;
    int start = (s.log_count > max_visible) ? s.log_count - max_visible : 0;
    float y = 740;
    if (s.log_count == 0) {
        sf::Text t = mkText(f, "No events yet.", 10, Pal::TEXTDIM, 0, 0);
        sf::FloatRect b = t.getLocalBounds();
        t.setPosition(640 - b.width / 2, 755);
        w.draw(t);
        return;
    }
    for (int i = start; i < s.log_count; ++i) {
        std::string line = s.log_buf[i].msg;
        if (line.empty()) continue;
        sf::Color c = logColorFor(line);
        bool is_dl = (line.find("[DEADLOCK]") == 0);
        bool is_death = (line.find("[DEATH]") == 0);
        if (is_dl) c.a = pulseAlpha(2.0f, 150, 255);
        // Truncate to fit within 1260 px from x=14
        sf::Text candidate(line, f, 11);
        if (is_death) candidate.setStyle(sf::Text::Bold);
        while (!line.empty() && candidate.getLocalBounds().width > 1260) {
            line.pop_back();
            candidate.setString(line + "...");
        }
        sf::Text txt = mkText(f, candidate.getString().toAnsiString(), 11, c, 14, y, is_death);
        w.draw(txt);
        y += 14;
        if (y > 798) break;
    }
}

void drawOverlay(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s) {
    if (s.phase != PHASE_WIN && s.phase != PHASE_LOSE && s.phase != PHASE_QUIT)
        return;
    drawRect(w, 0, 0, 1280, 800, sf::Color(Pal::BG.r, Pal::BG.g, Pal::BG.b, 220));

    const char *big_str = "ENDED";
    sf::Color big_col = Pal::TEXT;
    const char *sub_str = "";
    if (s.phase == PHASE_WIN)  { big_str = "VICTORY";        big_col = Pal::AMBER;
                                 sub_str = "10 enemies defeated"; }
    if (s.phase == PHASE_LOSE) { big_str = "DEFEATED";       big_col = Pal::CRIMSON;
                                 sub_str = "All players have fallen"; }
    if (s.phase == PHASE_QUIT) { big_str = "MISSION ABORTED";big_col = Pal::VIOLET;
                                 sub_str = "Operation terminated"; }

    // Glow copies behind the big text
    for (int i = 1; i <= 4; ++i) {
        sf::Text g(big_str, f, 56);
        g.setStyle(sf::Text::Bold);
        g.setFillColor(sf::Color(big_col.r, big_col.g, big_col.b, 15));
        sf::FloatRect gb = g.getLocalBounds();
        g.setPosition(640 - gb.width / 2 + i, 300 + i);
        w.draw(g);
    }
    sf::Text big = mkText(f, big_str, 56, big_col, 0, 0, true);
    sf::FloatRect b = big.getLocalBounds();
    big.setPosition(640 - b.width / 2, 300);
    w.draw(big);

    sf::Text sub = mkText(f, sub_str, 14, Pal::TEXT2, 0, 0);
    sf::FloatRect b2 = sub.getLocalBounds();
    sub.setPosition(640 - b2.width / 2, 400);
    w.draw(sub);

    // Blinking exit hint.
    float t = G_anim_clock.getElapsedTime().asSeconds();
    if (std::fmod(t, 1.0f) < 0.6f) {
        sf::Text ex = mkText(f, "press any key to exit", 12, Pal::TEXTDIM, 0, 460);
        sf::FloatRect b3 = ex.getLocalBounds();
        ex.setPosition(640 - b3.width / 2, 460);
        w.draw(ex);
    }
}

// ---------- Inventory overlay ----------
void drawInventoryOverlay(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s) {
    if (!G_show_inventory) return;

    // Semi-transparent backdrop
    drawRect(w, 0, 0, 1280, 800, sf::Color(0x05, 0x07, 0x0B, 230));

    // Title
    float cx = 640;
    sf::Text title = mkText(f, "// INVENTORY VIEW", 22, Pal::CYAN, 0, 20, true);
    sf::FloatRect tb = title.getLocalBounds();
    title.setPosition(cx - tb.width / 2, 20);
    w.draw(title);
    drawRect(w, cx - 400, 52, 800, 2, Pal::BORDER);

    // Hint
    sf::Text hint = mkText(f, "[TAB] Close", 10, Pal::TEXT2, 0, 28);
    sf::FloatRect hb = hint.getLocalBounds();
    hint.setPosition(cx + 400 - hb.width, 28);
    w.draw(hint);

    float panel_y = 64;
    for (int pi = 0; pi < MAX_PLAYERS; ++pi) {
        const Entity &p = s.players[pi];
        if (!p.active) continue;

        // Player header
        float panel_x = 100;
        float panel_w = 1080;
        drawRect(w, panel_x, panel_y, panel_w, 28,
                 sf::Color(Pal::CYAN.r, Pal::CYAN.g, Pal::CYAN.b, 20),
                 Pal::CYAN, 1);
        char phdr[64];
        snprintf(phdr, sizeof(phdr), "%s — %d/%d HP — %d slots used",
                 p.name, p.hp, p.max_hp, 0);
        // Count used slots
        int used = 0;
        for (int i = 0; i < INVENTORY_SIZE; ++i)
            if (p.inv_slot[i] != W_NONE) used++;
        snprintf(phdr, sizeof(phdr), "%s  |  HP: %d/%d  |  Slots: %d/%d",
                 p.name, p.hp, p.max_hp, used, INVENTORY_SIZE);
        w.draw(mkText(f, phdr, 13, Pal::CYAN, panel_x + 12, panel_y + 6, true));
        panel_y += 34;

        // Enumerate distinct weapon instances
        int found_insts[INVENTORY_SIZE];
        int found_wids[INVENTORY_SIZE];
        int found_sizes[INVENTORY_SIZE];
        int nfound = 0;
        for (int i = 0; i < INVENTORY_SIZE; ++i) {
            if (p.inv_slot[i] == W_NONE || !p.inv_head[i]) continue;
            int wid = p.inv_slot[i];
            int inst = p.inv_inst[i];
            // Count how many slots this instance uses
            int sz = 0;
            for (int j = 0; j < INVENTORY_SIZE; ++j)
                if (p.inv_inst[j] == inst && p.inv_slot[j] == wid) sz++;
            found_insts[nfound] = inst;
            found_wids[nfound] = wid;
            found_sizes[nfound] = sz;
            nfound++;
        }

        if (nfound == 0) {
            w.draw(mkText(f, "  (empty inventory)", 11, Pal::TEXTDIM,
                          panel_x + 20, panel_y + 2));
            panel_y += 20;
        } else {
            // Column headers
            w.draw(mkText(f, "WEAPON", 9, Pal::TEXT2, panel_x + 20, panel_y, true));
            w.draw(mkText(f, "DMG", 9, Pal::TEXT2, panel_x + 280, panel_y, true));
            w.draw(mkText(f, "SLOTS", 9, Pal::TEXT2, panel_x + 380, panel_y, true));
            w.draw(mkText(f, "TYPE", 9, Pal::TEXT2, panel_x + 480, panel_y, true));
            panel_y += 16;
            drawRect(w, panel_x + 16, panel_y, panel_w - 32, 1, Pal::BORDER);
            panel_y += 4;

            for (int k = 0; k < nfound; ++k) {
                int wid = found_wids[k];
                const WeaponSpec &ws = weapon_spec(wid);
                bool is_artifact = (wid == W_SOLAR_CORE || wid == W_LUNAR_BLADE ||
                                    wid == W_ECLIPSE_RELIC);
                sf::Color row_col = is_artifact ? Pal::VIOLET : Pal::TEXT;

                // Weapon name
                w.draw(mkText(f, ws.name, 12, row_col, panel_x + 20, panel_y));

                // Damage
                char dbuf[16]; snprintf(dbuf, sizeof(dbuf), "%d", ws.damage);
                w.draw(mkText(f, dbuf, 12, Pal::AMBER, panel_x + 280, panel_y));

                // Slot usage
                char sbuf[16]; snprintf(sbuf, sizeof(sbuf), "%d/%d",
                                        found_sizes[k], ws.slot_size);
                w.draw(mkText(f, sbuf, 12, Pal::TEXT2, panel_x + 380, panel_y));

                // Type badge
                const char *type = is_artifact ? "ARTIFACT" : "WEAPON";
                sf::Color badge_c = is_artifact ? Pal::VIOLET : Pal::AMBER;
                sf::Text bt = mkText(f, type, 9, badge_c, 0, 0, true);
                sf::FloatRect bb = bt.getLocalBounds();
                float bw = bb.width + 10;
                drawRect(w, panel_x + 480, panel_y + 1, bw, 14,
                         sf::Color(badge_c.r, badge_c.g, badge_c.b, 30),
                         badge_c, 1);
                bt.setPosition(panel_x + 485, panel_y + 2);
                w.draw(bt);

                panel_y += 18;
            }
        }

        // LTS (Long-Term Storage)
        if (p.lts_count > 0) {
            panel_y += 4;
            char lbuf[64];
            snprintf(lbuf, sizeof(lbuf), "  LTS (%d items):", p.lts_count);
            w.draw(mkText(f, lbuf, 10, Pal::TEXT2, panel_x + 16, panel_y));
            panel_y += 14;
            for (int j = 0; j < p.lts_count && j < LTS_SIZE; ++j) {
                char eb[64];
                snprintf(eb, sizeof(eb), "    [%d] %s", j,
                         weapon_spec(p.lts[j]).name);
                w.draw(mkText(f, eb, 10, Pal::TEXTDIM, panel_x + 20, panel_y));
                panel_y += 13;
            }
        }

        panel_y += 12;
        if (panel_y > 740) break;  // don't overflow off screen
    }

    // Slot visualization at bottom
    float vis_y = std::max(panel_y + 10.0f, 600.0f);
    if (vis_y < 720) {
        drawRect(w, 100, vis_y, 1080, 1, Pal::BORDER);
        w.draw(mkText(f, "// SLOT MAP (20 slots per player)", 10, Pal::TEXT2,
                      120, vis_y + 6));
        vis_y += 22;
        for (int pi = 0; pi < MAX_PLAYERS; ++pi) {
            const Entity &p = s.players[pi];
            if (!p.active) continue;
            w.draw(mkText(f, p.name, 10, Pal::CYAN, 120, vis_y, true));
            for (int i = 0; i < INVENTORY_SIZE; ++i) {
                int wid = p.inv_slot[i];
                sf::Color c = Pal::BORDER;
                if (wid != W_NONE && p.inv_head[i]) {
                    if (wid == W_SOLAR_CORE || wid == W_LUNAR_BLADE ||
                        wid == W_ECLIPSE_RELIC) c = Pal::VIOLET;
                    else c = Pal::AMBER;
                } else if (wid != W_NONE) {
                    c = sf::Color(Pal::TEXT2.r, Pal::TEXT2.g, Pal::TEXT2.b, 180);
                }
                float sx = 180 + i * 18;
                drawRect(w, sx, vis_y, 14, 14, c, Pal::BORDER, 1);
            }
            vis_y += 22;
        }
    }
}

// ---------- Main render dispatch ----------
void draw_state(sf::RenderWindow &w, sf::Font &f, const SnapshotState &s) {
    w.clear(Pal::BG);
    drawTopBar(w, f, s);
    drawPlayerPanel(w, f, s);
    drawEnemyPanel(w, f, s);
    drawBattleField(w, f, s);
    drawActionBar(w, f, s);
    drawLogPanel(w, f, s);
    drawInventoryOverlay(w, f, s);
    drawOverlay(w, f, s);
}

// ---------- Input routing ----------
void route_key_to_active(GameState *gs, int ch) {
    pthread_mutex_lock(&gs->state_mutex);
    int active = gs->active_global;
    pthread_mutex_unlock(&gs->state_mutex);
    if (active < 0 || active >= MAX_PLAYERS) return;
    if (!G_player_ready[active]) return;
    pthread_mutex_lock(&G_key_mutex[active]);
    G_key_queue[active].push(ch);
    pthread_cond_broadcast(&G_key_cv[active]);
    pthread_mutex_unlock(&G_key_mutex[active]);
}

int wait_key_for_player(int idx) {
    int ch = 0;
    pthread_mutex_lock(&G_key_mutex[idx]);
    while (G_key_queue[idx].empty() && !G_shutdown) {
        pthread_cond_wait(&G_key_cv[idx], &G_key_mutex[idx]);
    }
    if (!G_key_queue[idx].empty()) {
        ch = G_key_queue[idx].front();
        G_key_queue[idx].pop();
    }
    pthread_mutex_unlock(&G_key_mutex[idx]);
    return ch;
}

// ---------- Player input prompts ----------
int prompt_int(int idx, const char *label, int lo, int hi) {
    pthread_mutex_lock(&G_prompt_mutex);
    G_prompt_label = label;
    G_prompt_input = "";
    G_prompt_active = 1;
    G_prompt_player = idx;
    pthread_mutex_unlock(&G_prompt_mutex);

    while (!G_shutdown) {
        int ch = wait_key_for_player(idx);
        if (G_shutdown || ch == 0) break;
        if (ch == '\b' || ch == 8) {
            pthread_mutex_lock(&G_prompt_mutex);
            if (!G_prompt_input.empty()) G_prompt_input.pop_back();
            pthread_mutex_unlock(&G_prompt_mutex);
        } else if (ch == '\r' || ch == '\n') {
            break;
        } else if (ch >= '0' && ch <= '9') {
            pthread_mutex_lock(&G_prompt_mutex);
            G_prompt_input += (char)ch;
            pthread_mutex_unlock(&G_prompt_mutex);
        }
    }

    int val = 0;
    pthread_mutex_lock(&G_prompt_mutex);
    val = std::atoi(G_prompt_input.c_str());
    G_prompt_active = 0;
    pthread_mutex_unlock(&G_prompt_mutex);
    if (val < lo) val = lo;
    if (val > hi) val = hi;
    return val;
}

int prompt_choice(int idx, const char *label, const char *allowed) {
    pthread_mutex_lock(&G_prompt_mutex);
    G_prompt_label = std::string(label) + " [" + allowed + "]";
    G_prompt_input = "";
    G_prompt_active = 1;
    G_prompt_player = idx;
    pthread_mutex_unlock(&G_prompt_mutex);

    int picked = 0;
    while (!G_shutdown) {
        int ch = wait_key_for_player(idx);
        if (G_shutdown || ch == 0) break;
        if (ch < 256 && strchr(allowed, tolower(ch))) { picked = tolower(ch); break; }
        if (ch < 256 && strchr(allowed, toupper(ch))) { picked = tolower(ch); break; }
    }

    pthread_mutex_lock(&G_prompt_mutex);
    G_prompt_active = 0;
    pthread_mutex_unlock(&G_prompt_mutex);
    return picked;
}

void player_turn(GameState *gs, Entity *p) {
    int pidx = p->local_id;

    // Pickup-prompt loop: any open drop is offered to the active player.
    while (true) {
        int drop_w = W_NONE, slot = -1;
        pthread_mutex_lock(&gs->state_mutex);
        for (int i = 0; i < MAX_PENDING_DROPS; ++i) {
            if (gs->pending_drops[i].weapon != W_NONE && gs->pending_drops[i].open) {
                drop_w = gs->pending_drops[i].weapon;
                slot = i;
                break;
            }
        }
        pthread_mutex_unlock(&gs->state_mutex);
        if (drop_w == W_NONE) break;

        const WeaponSpec &ws = weapon_spec(drop_w);
        char lbl[160];
        snprintf(lbl, sizeof(lbl), "Pick up %s? (DMG:%d, %d slots) (y/n)",
                 ws.name, ws.damage, ws.slot_size);
        int c = prompt_choice(pidx, lbl, "yn");
        p->action_param = slot;
        p->pending_action = (c == 'y') ? ACT_PICKUP : ACT_DECLINE;
        return;
    }

    char lbl[160];
    snprintf(lbl, sizeof(lbl),
             "P%d action: (s)trike (x)exhaust (w)pn (i)swap (h)eal (u)lt "
             "(a)cquire (r)elease (k)skip (q)uit",
             p->local_id + 1);
    int c = prompt_choice(pidx, lbl, "sxwihuarkq");
    switch (c) {
    case 's': {
        int alive[MAX_ENEMIES]; int n = 0;
        for (int i = 0; i < MAX_ENEMIES; ++i)
            if (gs->enemies[i].active && gs->enemies[i].alive) alive[n++] = i;
        if (n == 0) { p->pending_action = ACT_SKIP; return; }
        int choice = prompt_int(pidx, "Target enemy index (1..9):", 1, MAX_ENEMIES);
        int idx = choice - 1;
        if (idx < 0 || idx >= MAX_ENEMIES ||
            !gs->enemies[idx].active || !gs->enemies[idx].alive) idx = alive[0];
        p->pending_action = ACT_STRIKE;
        p->action_target  = idx;
        break;
    }
    case 'x':
        p->pending_action = ACT_EXHAUST;
        p->action_target = prompt_int(pidx, "Target enemy (1..9):", 1, MAX_ENEMIES) - 1;
        break;
    case 'w': {
        int insts[INVENTORY_SIZE], wids[INVENTORY_SIZE];
        int n = inv_enumerate(p, insts, wids, INVENTORY_SIZE);
        if (n == 0) { p->pending_action = ACT_SKIP; return; }
        std::string list = "Weapons: ";
        for (int i = 0; i < n; ++i) {
            const WeaponSpec &ws = weapon_spec(wids[i]);
            char buf[80];
            snprintf(buf, sizeof(buf), "%d=%s(DMG:%d) ", i+1, ws.name, ws.damage);
            list += buf;
        }
        list += "Pick #:";
        int pick = prompt_int(pidx, list.c_str(), 1, n) - 1;
        p->pending_action = ACT_USE_WEAPON;
        p->action_param   = insts[pick];
        p->action_target  = prompt_int(pidx, "Target enemy (1..9):", 1, MAX_ENEMIES) - 1;
        break;
    }
    case 'i':
        if (p->lts_count == 0) { p->pending_action = ACT_SKIP; return; }
        p->pending_action = ACT_SWAP_IN;
        p->action_param = prompt_int(pidx, "LTS index (1..):", 1, p->lts_count) - 1;
        break;
    case 'h': p->pending_action = ACT_HEAL; break;
    case 'u': p->pending_action = ACT_ULTIMATE; break;
    case 'a':
        p->pending_action = ACT_ACQUIRE;
        p->action_target  = prompt_int(pidx, "Artifact (1=SC 2=LB 3=ER):", 1, NUM_ARTIFACTS) - 1;
        break;
    case 'r':
        p->pending_action = ACT_RELEASE;
        p->action_target  = prompt_int(pidx, "Artifact to release (1/2/3):", 1, NUM_ARTIFACTS) - 1;
        break;
    case 'q':
        if (gs->arbiter_pid > 0) kill(gs->arbiter_pid, SIGTERM);
        p->pending_action = ACT_SKIP;
        G_shutdown = 1;
        break;
    case 'k':
    default: p->pending_action = ACT_SKIP; break;
    }
}

// Demo-mode scripted player turn.
void demo_player_turn(GameState *gs, Entity *p) {
    int first_alive = -1;
    for (int i = 0; i < MAX_ENEMIES; ++i)
        if (gs->enemies[i].active && gs->enemies[i].alive) { first_alive = i; break; }
    
    int turn = p->turns_taken;

    // Check for open drops to exercise ACT_PICKUP.
    for (int i = 0; i < MAX_PENDING_DROPS; ++i) {
        if (gs->pending_drops[i].weapon != W_NONE && gs->pending_drops[i].open) {
            p->pending_action = ACT_PICKUP;
            p->action_param = i;
            return;
        }
    }

    if (p->local_id == 0) {
        // P1: Artifact and Combat cycle
        if (turn == 0)      { p->pending_action = ACT_ACQUIRE; p->action_target = 0; } // Solar Core
        else if (turn == 1) { p->pending_action = ACT_ACQUIRE; p->action_target = 1; } // Lunar Blade
        else if (turn == 2) { p->pending_action = ACT_ULTIMATE; }
        else if (turn == 3) { p->pending_action = ACT_RELEASE; p->action_target = 0; } // Test release
        else if (turn == 4) { p->pending_action = ACT_ACQUIRE; p->action_target = 0; } // Test re-acquire
        else if (turn == 5 && first_alive >= 0) { p->pending_action = ACT_EXHAUST; p->action_target = first_alive; }
        else if (first_alive >= 0) {
            // Use weapon if we have one.
            int insts[INVENTORY_SIZE], wids[INVENTORY_SIZE];
            int n = inv_enumerate(p, insts, wids, INVENTORY_SIZE);
            if (n > 0) {
                p->pending_action = ACT_USE_WEAPON;
                p->action_param = insts[0];
                p->action_target = first_alive;
            } else {
                p->pending_action = ACT_STRIKE;
                p->action_target = first_alive;
            }
        } else {
            p->pending_action = ACT_SKIP;
        }
    } else {
        // P2: Support and Combat cycle
        if (p->hp < p->max_hp) { p->pending_action = ACT_HEAL; }
        else if (p->lts_count > 0) { p->pending_action = ACT_SWAP_IN; p->action_param = 0; }
        else if (first_alive >= 0) { p->pending_action = ACT_STRIKE; p->action_target = first_alive; }
        else { p->pending_action = ACT_SKIP; }
    }
}

void *player_thread(void *arg) {
    int idx = (int)(intptr_t)arg;
    Entity *p = &G_gs->players[idx];
    p->host_pid = getpid();

    sigset_t s; sigemptyset(&s); sigaddset(&s, SIGUSR2);
    pthread_sigmask(SIG_UNBLOCK, &s, nullptr);

    G_player_threads[idx] = pthread_self();
    G_player_ready[idx]   = 1;

    while (!G_shutdown && G_gs->phase == PHASE_RUNNING) {
        int rc;
        do { rc = sem_wait(&p->turn_sem); }
        while (rc != 0 && errno == EINTR);
        if (G_shutdown || G_gs->phase != PHASE_RUNNING) break;
        if (!p->alive) break;

        if (G_gs->demo_mode) demo_player_turn(G_gs, p);
        else                 player_turn(G_gs, p);
        sem_post(&p->action_ready);
    }
    G_player_ready[idx] = 0;
    return nullptr;
}

// ---------- Main-thread SFML loop ----------
void run_sfml_main(GameState *gs) {
    sf::RenderWindow window(sf::VideoMode(1280, 800),
                            "Chrono Rift — Void Tactical",
                            sf::Style::Titlebar | sf::Style::Close);
    window.setFramerateLimit(60);

    sf::Font font;
    bool loaded = !G_font_path.empty() && font.loadFromFile(G_font_path);
    if (!loaded) {
        const char *fallbacks[] = {
            "assets/font.ttf", "../assets/font.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
            nullptr
        };
        for (int i = 0; fallbacks[i]; ++i)
            if (font.loadFromFile(fallbacks[i])) { loaded = true; break; }
        if (!loaded) fprintf(stderr, "[hip] Failed to load any font\n");
    }

    // Load animated character sprites once (idempotent — safe to call again).
    load_all_sprites();
    G_sprite_clock.restart();

    // Linger a couple of seconds after game-end so the player can read the
    // overlay before the window auto-closes.
    time_t end_seen_at = 0;
    while (window.isOpen() && !G_shutdown) {
        sf::Event event;
        while (window.pollEvent(event)) {
            if (event.type == sf::Event::Closed) {
                G_shutdown = 1;
                if (gs->arbiter_pid > 0) kill(gs->arbiter_pid, SIGTERM);
                window.close();
            } else if (event.type == sf::Event::KeyPressed &&
                       event.key.code == sf::Keyboard::Tab) {
                G_show_inventory = !G_show_inventory;
            } else if (event.type == sf::Event::TextEntered) {
                route_key_to_active(gs, (int)event.text.unicode);
            } else if (event.type == sf::Event::KeyPressed &&
                       (gs->phase == PHASE_WIN || gs->phase == PHASE_LOSE ||
                        gs->phase == PHASE_QUIT)) {
                // Tell arbiter to shut down
                if (gs->arbiter_pid > 0) kill(gs->arbiter_pid, SIGTERM);
                G_shutdown = 1;
                window.close();
            }
        }

        // Advance sprite animation timers.
        update_all_sprites();

        const SnapshotState &s = G_snap[G_snap_front.load(std::memory_order_acquire)];
        if (s.valid) draw_state(window, font, s);
        window.display();

        // Auto-exit if the arbiter ended the game and the user didn't press
        // a key within ~5 s of the end-screen overlay.
        if (gs->phase == PHASE_WIN || gs->phase == PHASE_LOSE ||
            gs->phase == PHASE_QUIT) {
            if (end_seen_at == 0) end_seen_at = time(nullptr);
            else if (time(nullptr) - end_seen_at >= 5) {
                if (gs->arbiter_pid > 0) kill(gs->arbiter_pid, SIGTERM);
                G_shutdown = 1;
                window.close();
            }
        }
    }

    // Wake any per-player threads waiting on input.
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        pthread_mutex_lock(&G_key_mutex[i]);
        pthread_cond_broadcast(&G_key_cv[i]);
        pthread_mutex_unlock(&G_key_mutex[i]);
    }
    if (window.isOpen()) window.close();
}

// Demo mode renderer: prints game state to stderr for headless runs
void *text_render_thread(void *arg) {
    GameState *gs = static_cast<GameState *>(arg);
    int ticks = 0;
    while (!G_shutdown && gs->phase == PHASE_RUNNING) {
        if (++ticks % 20 == 0) {
            pthread_mutex_lock(&gs->state_mutex);
            fprintf(stderr, "[render] kills=%d/%d  spawned=%d  active=%d\n",
                    gs->enemies_killed, KILL_GOAL, gs->total_enemies_spawned,
                    gs->active_global);
            pthread_mutex_unlock(&gs->state_mutex);
        }
        struct timespec ts { 0, 100'000'000 };
        nanosleep(&ts, nullptr);
    }
    return nullptr;
}

} // namespace

int main(int argc, char **argv) {
    int join_slot = -1;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--join" && i + 1 < argc) join_slot = std::atoi(argv[++i]);
    }

    // Block SIGUSR2 on the main thread; only the targeted player thread
    // unblocks it so stuns reach exactly that thread.
    sigset_t block; sigemptyset(&block); sigaddset(&block, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &block, nullptr);

    install_signals();

    GameState *gs = shm_open_gamestate(false);
    if (!gs) { fprintf(stderr, "[hip] shared memory not available\n"); return 1; }
    G_gs = gs;
    G_game_start_time = time(nullptr);

    if (join_slot >= 0) {
        if (join_slot >= MAX_PLAYERS || !gs->multiplayer_mode) {
            fprintf(stderr, "[hip] --join requires --multiplayer arbiter and slot in [0,%d]\n",
                    MAX_PLAYERS - 1);
            return 2;
        }
        if (!gs->players[join_slot].active) {
            fprintf(stderr, "[hip] slot %d not active\n", join_slot);
            return 2;
        }
        if (gs->joined[join_slot]) {
            fprintf(stderr, "[hip] slot %d already joined (pid %d)\n",
                    join_slot, gs->hip_pids[join_slot]);
            return 2;
        }
        gs->hip_pids[join_slot] = getpid();
        gs->joined[join_slot]  = 1;
    } else {
        gs->hip_pid = getpid();
    }

    for (int i = 0; i < MAX_PLAYERS; ++i) {
        pthread_mutex_init(&G_key_mutex[i], nullptr);
        pthread_cond_init(&G_key_cv[i], nullptr);
    }
    pthread_mutex_init(&G_prompt_mutex, nullptr);

    // Resolve font path relative to argv[0] / /proc/self/exe.
    {
        char exe[PATH_MAX] = {0};
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n > 0) {
            exe[n] = 0;
            char *dir = dirname(exe);
            std::string cand[] = {
                std::string(dir) + "/assets/font.ttf",
                std::string(dir) + "/../assets/font.ttf",
            };
            struct stat st;
            for (const auto &c : cand)
                if (stat(c.c_str(), &st) == 0) { G_font_path = c; break; }
        }
    }

    while (gs->phase == PHASE_SETUP && !G_shutdown) {
        struct timespec t { 0, 100'000'000 };
        nanosleep(&t, nullptr);
    }

    bool demo = (gs->demo_mode != 0);

    // Snapshot thread: copies shared state into double-buffer ~30 fps.
    pthread_t snap_tid = 0;
    pthread_create(&snap_tid, nullptr, snapshot_thread, gs);

    pthread_t demo_render_tid = 0;
    if (demo) pthread_create(&demo_render_tid, nullptr, text_render_thread, gs);

    pthread_t p_tids[MAX_PLAYERS];
    int spawned = 0;
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        if (!gs->players[i].active) continue;
        if (join_slot >= 0 && i != join_slot) continue;
        gs->players[i].host_pid = getpid();
        pthread_create(&p_tids[spawned++], nullptr, player_thread,
                       (void *)(intptr_t)i);
    }
    shm_log(gs, "[hip] %d player thread(s) running%s", spawned,
            join_slot >= 0 ? " [MP]" : "");

    if (demo) {
        // Demo mode: still keep the snapshot thread running, but no SFML
        // window so headless CI can run. Just wait for game end.
        while (!G_shutdown && gs->phase == PHASE_RUNNING) {
            struct timespec t { 0, 250'000'000 };
            nanosleep(&t, nullptr);
        }
    } else {
        run_sfml_main(gs);
    }

    for (int i = 0; i < MAX_PLAYERS; ++i) sem_post(&gs->players[i].turn_sem);
    for (int i = 0; i < spawned; ++i) pthread_join(p_tids[i], nullptr);
    if (demo_render_tid) pthread_join(demo_render_tid, nullptr);
    if (snap_tid) pthread_join(snap_tid, nullptr);

    const char *phase_txt =
        gs->phase == PHASE_WIN  ? "VICTORY"  :
        gs->phase == PHASE_LOSE ? "DEFEAT"   :
        gs->phase == PHASE_QUIT ? "QUIT"     : "ENDED";
    fprintf(stderr, "[hip] game phase: %s\n", phase_txt);
    return 0;
}
