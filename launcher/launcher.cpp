// launcher.cpp — Main menu for Chrono Rift (polished layout).
//
// Pixel-exact zones:
//   Top bar       : 0, 0, 1280, 48
//   Title zone    : 0, 48, 1280, 160
//   Menu column   : 60, 208, 640, 512
//   Preview panel : 720, 208, 552, 512
//   Footer        : 0, 720, 1280, 80
#include "../hip/assets.h"

#include <SFML/Graphics.hpp>
#include <unistd.h>
#include <sys/wait.h>
#include <csignal>
#include <sys/stat.h>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <cmath>
#include <ctime>
#include <vector>
#include <string>
#include <algorithm>

namespace {

// ---------- Palette ----------
namespace Pal {
    const sf::Color BG       (0x0A, 0x0C, 0x10);
    const sf::Color BG_DEEP  (0x05, 0x07, 0x0B);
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
}

const int WIN_W = 1280;
const int WIN_H = 800;

// ---------- Menu items ----------
struct MenuItem {
    std::string label;
    std::string sublabel;
    int         players;     // 0 = n/a
    bool        demo;
    bool        multiplayer;
    bool        quit;
    std::string badge;       // "1P" / "2P" / "DEMO" / "LAN" / ""
    sf::Color   badge_col;
};

std::vector<MenuItem> g_menu = {
    {"SINGLE PLAYER",    "1 hero | 9 enemies | reach 10 kills", 1, false, false, false, "1P",   Pal::AMBER},
    {"DUO COOP",         "2 heroes | shared screen",              2, false, false, false, "2P",   Pal::AMBER},
    {"3-PLAYER COOP",    "3 heroes | shared screen",              3, false, false, false, "3P",   Pal::AMBER},
    {"4-PLAYER COOP",    "4 heroes | full party",                 4, false, false, false, "4P",   Pal::AMBER},
    {"MULTIPLAYER LOCAL","2 heroes | separate HIP processes",     2, false, true,  false, "LAN",  Pal::HP_GREEN},
    {"DEMO MODE",        "scripted run | generates trace.csv",    2, true,  false, false, "DEMO", Pal::VIOLET},
    {"QUIT",             "exit to shell",                           0, false, false, true,  "",     Pal::CRIMSON},
};

// ---------- Helpers ----------
sf::Text mkText(sf::Font &f, const std::string &s, unsigned size,
                sf::Color col, float x, float y, bool bold = false) {
    sf::Text t(s, f, size);
    t.setFillColor(col);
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
    if (outline.a > 0 && thickness > 0) {
        r.setOutlineColor(outline);
        r.setOutlineThickness(thickness);
    }
    w.draw(r);
}

// Draw centered text given center (cx, cy). Returns the actual width for
// layouts that need to place neighbours.
float drawTextCentered(sf::RenderWindow &w, sf::Font &f, const std::string &s,
                       unsigned size, sf::Color col, float cx, float cy,
                       bool bold = false) {
    sf::Text t(s, f, size);
    t.setFillColor(col);
    if (bold) t.setStyle(sf::Text::Bold);
    sf::FloatRect b = t.getLocalBounds();
    t.setOrigin(b.left + b.width / 2.0f, b.top + b.height / 2.0f);
    t.setPosition(cx, cy);
    w.draw(t);
    return b.width;
}

// Truncate string to fit within max_w pixels at given font+size. Appends … .
std::string fitText(sf::Font &f, const std::string &s, unsigned size,
                    float max_w, bool bold = false) {
    sf::Text t(s, f, size);
    if (bold) t.setStyle(sf::Text::Bold);
    if (t.getLocalBounds().width <= max_w) return s;
    std::string out = s;
    while (!out.empty()) {
        out.pop_back();
        sf::Text tt(out + "...", f, size);
        if (bold) tt.setStyle(sf::Text::Bold);
        if (tt.getLocalBounds().width <= max_w) return out + "...";
    }
    return "...";
}

std::string resolve_arbiter(const char *argv0) {
    std::string a = argv0 ? argv0 : "./launcher";
    auto slash = a.find_last_of('/');
    std::string dir = (slash == std::string::npos) ? "." : a.substr(0, slash);
    std::string cand = dir + "/arbiter";
    struct stat st;
    if (stat(cand.c_str(), &st) == 0) return cand;
    if (stat("./build/arbiter", &st) == 0) return "./build/arbiter";
    if (stat("./arbiter", &st) == 0) return "./arbiter";
    return cand;
}

std::string resolve_hip(const char *argv0) {
    std::string a = argv0 ? argv0 : "./launcher";
    auto slash = a.find_last_of('/');
    std::string dir = (slash == std::string::npos) ? "." : a.substr(0, slash);
    std::string cand = dir + "/hip";
    struct stat st;
    if (stat(cand.c_str(), &st) == 0) return cand;
    if (stat("./build/hip", &st) == 0) return "./build/hip";
    if (stat("./hip", &st) == 0) return "./hip";
    return cand;
}

// Store argv[0] globally so resolve_hip can use it from launch_arbiter.
const char *g_argv0 = nullptr;

void launch_arbiter(const std::string &arbiter_path, const MenuItem &item, int seed) {
    pid_t pid = fork();
    if (pid < 0) { perror("[launcher] fork"); return; }
    if (pid == 0) {
        std::vector<std::string> args = { arbiter_path };
        char seed_buf[24];   snprintf(seed_buf, sizeof(seed_buf), "%d", seed);
        char play_buf[8];    snprintf(play_buf, sizeof(play_buf), "%d", item.players);
        args.push_back("--seed");    args.push_back(seed_buf);
        if (item.players > 0) {
            args.push_back("--players"); args.push_back(play_buf);
        }
        if (item.demo)        args.push_back("--demo");
        if (item.multiplayer) args.push_back("--multiplayer");

        std::vector<char*> argv;
        for (auto &s : args) argv.push_back(const_cast<char*>(s.c_str()));
        argv.push_back(nullptr);
        execv(arbiter_path.c_str(), argv.data());
        perror("[launcher] execv arbiter");
        _exit(127);
    }

    // For multiplayer: spawn hip --join processes after a brief delay
    // so the arbiter has time to create shared memory.
    pid_t hip_pids[4];
    int n_hips = 0;
    if (item.multiplayer && item.players > 0) {
        // Wait for the arbiter to set up shared memory
        struct timespec delay { 1, 0 };  // 1 second
        nanosleep(&delay, nullptr);

        std::string hip_path = resolve_hip(g_argv0);
        fprintf(stderr, "[launcher] spawning %d hip clients (hip=%s)\n",
                item.players, hip_path.c_str());

        for (int i = 0; i < item.players; ++i) {
            pid_t hp = fork();
            if (hp < 0) { perror("[launcher] fork hip"); continue; }
            if (hp == 0) {
                char slot_buf[8];
                snprintf(slot_buf, sizeof(slot_buf), "%d", i);
                execl(hip_path.c_str(), hip_path.c_str(),
                      "--join", slot_buf, nullptr);
                perror("[launcher] execv hip");
                _exit(127);
            }
            hip_pids[n_hips++] = hp;
        }
    }

    // Wait for the arbiter to finish
    int status = 0;
    waitpid(pid, &status, 0);

    // Clean up hip processes (they should exit on their own when arbiter
    // sends SIGTERM, but reap them to avoid zombies).
    for (int i = 0; i < n_hips; ++i) {
        kill(hip_pids[i], SIGTERM);
        waitpid(hip_pids[i], nullptr, 0);
    }
}

// ---------- Zone draws ----------
void drawBackground(sf::RenderWindow &w, float t) {
    w.clear(Pal::BG);
    // Scanlines
    for (int y = 0; y < WIN_H; y += 4)
        drawRect(w, 0, y, WIN_W, 1, sf::Color(255, 255, 255, 5));
    // Vertical grid lines every 80 px
    for (int x = 0; x < WIN_W; x += 80)
        drawRect(w, x, 0, 1, WIN_H, sf::Color(255, 255, 255, 3));
    // Moving scan sweep
    float sweep_y = std::fmod(t * 120.0f, (float)WIN_H);
    drawRect(w, 0, sweep_y, WIN_W, 2, sf::Color(0x00, 0xD4, 0xFF, 18));
}

void drawTopBar(sf::RenderWindow &w, sf::Font &f, int seed, float t) {
    drawRect(w, 0, 0, WIN_W, 48, Pal::BG_DEEP);
    drawRect(w, 0, 47, WIN_W, 1, Pal::BORDER);
    // Left tag
    drawRect(w, 16, 20, 8, 8, Pal::CYAN);
    w.draw(mkText(f, "[ CHRONO RIFT ]", 11, Pal::CYAN, 32, 18, true));
    // Right meta
    char buf[64];
    snprintf(buf, sizeof(buf), "BUILD 1.0 | SEED %06d | T+%05.1f", seed, t);
    sf::Text tt = mkText(f, buf, 11, Pal::TEXT2, 0, 0);
    sf::FloatRect b = tt.getLocalBounds();
    tt.setPosition(WIN_W - b.width - 8, 18);
    w.draw(tt);
}

void drawTitleZone(sf::RenderWindow &w, sf::Font &f, float t) {
    drawRect(w, 0, 48, WIN_W, 160, Pal::BG_DEEP);
    drawRect(w, 0, 207, WIN_W, 1, Pal::BORDER);

    // Glow copies of title
    const char *title = "C H R O N O   R I F T";
    for (int i = 1; i <= 3; ++i) {
        sf::Text g(title, f, 52);
        g.setStyle(sf::Text::Bold);
        g.setFillColor(sf::Color(0x00, 0xD4, 0xFF, 18));
        sf::FloatRect b = g.getLocalBounds();
        g.setOrigin(b.left + b.width / 2.0f, b.top + b.height / 2.0f);
        g.setPosition(640 + i, 118 + i);
        w.draw(g);
    }
    sf::Text big(title, f, 52);
    big.setStyle(sf::Text::Bold);
    big.setFillColor(Pal::CYAN);
    sf::FloatRect bb = big.getLocalBounds();
    big.setOrigin(bb.left + bb.width / 2.0f, bb.top + bb.height / 2.0f);
    big.setPosition(640, 118);
    w.draw(big);

    // Pulsing scan-line underneath title
    int alpha = 80 + (int)(60 * std::sin(t * 2.0f));
    if (alpha < 0) alpha = 0;
    if (alpha > 255) alpha = 255;
    drawRect(w, 640 - (bb.width / 2.0f + 20), 118 + bb.height / 2.0f + 12,
             bb.width + 40, 2,
             sf::Color(Pal::CYAN.r, Pal::CYAN.g, Pal::CYAN.b, alpha));

    // Subtitle
    drawTextCentered(w, f, "// VOID TACTICAL | TURN-BASED OS COMBAT", 14,
                     Pal::TEXT2, 640, 118 + bb.height / 2.0f + 28);
}

void drawMenuItem(sf::RenderWindow &w, sf::Font &f, const MenuItem &it,
                  float x, float y, float ww, float hh, bool selected) {
    // Background
    sf::Color bg = selected
        ? sf::Color(Pal::CYAN.r, Pal::CYAN.g, Pal::CYAN.b, 22)
        : Pal::PANEL;
    sf::Color outline = selected ? Pal::CYAN : Pal::BORDER;
    float thick = selected ? 2.0f : 1.0f;
    drawRect(w, x, y, ww, hh, bg, outline, thick);

    // Left accent bar
    if (selected)
        drawRect(w, x, y, 4, hh, Pal::CYAN);

    // Selector arrow
    if (selected) {
        sf::ConvexShape arrow;
        arrow.setPointCount(3);
        arrow.setPoint(0, {0, 0});
        arrow.setPoint(1, {12, 8});
        arrow.setPoint(2, {0, 16});
        arrow.setFillColor(Pal::CYAN);
        arrow.setPosition(x - 20, y + 22);
        w.draw(arrow);
    }

    // Player-count / mode badge (right side)
    float right_edge = x + ww - 8;
    if (!it.badge.empty()) {
        sf::Text bt(it.badge, f, 10);
        bt.setStyle(sf::Text::Bold);
        sf::FloatRect bb = bt.getLocalBounds();
        float badge_w = bb.width + 16;
        float badge_h = 20;
        float bx = right_edge - badge_w;
        float by = y + 8;
        sf::Color bgc = sf::Color(it.badge_col.r, it.badge_col.g, it.badge_col.b, 30);
        drawRect(w, bx, by, badge_w, badge_h, bgc, it.badge_col, 1);
        bt.setFillColor(it.badge_col);
        bt.setPosition(bx + 8, by + 3);
        w.draw(bt);
        right_edge = bx - 8;   // label must not overflow into badge
    }

    // Label
    sf::Color labelCol = it.quit
        ? Pal::CRIMSON
        : (selected ? Pal::TEXT : Pal::TEXT2);
    float label_max_w = right_edge - (x + 28);
    std::string label_str = fitText(f, it.label, 22, label_max_w, true);
    w.draw(mkText(f, label_str, 22, labelCol, x + 28, y + 8, true));

    // Sublabel
    sf::Color subCol = selected ? Pal::CYAN : Pal::TEXTDIM;
    std::string sub_str = fitText(f, it.sublabel, 12, label_max_w);
    w.draw(mkText(f, sub_str, 12, subCol, x + 28, y + 38));
}

void drawMenuColumn(sf::RenderWindow &w, sf::Font &f, int selected) {
    // Panel
    drawRect(w, 60, 208, 640, 512, Pal::PANEL);
    drawRect(w, 699, 208, 1, 512, Pal::BORDER);
    drawRect(w, 60, 208, 1, 512, Pal::BORDER);   // left wall
    drawRect(w, 60, 208, 640, 1, Pal::BORDER);   // top
    drawRect(w, 60, 719, 640, 1, Pal::BORDER);   // bottom

    // 7 items, h=60, gap=8; first at y=230
    float item_x = 76, item_w = 608;
    for (size_t i = 0; i < g_menu.size(); ++i) {
        float iy = 230 + (float)i * (60 + 8);
        drawMenuItem(w, f, g_menu[i], item_x, iy, item_w, 60,
                     (int)i == selected);
    }
}

void drawPreviewPanel(sf::RenderWindow &w, sf::Font &f,
                      std::vector<SpriteAnim> &players,
                      std::vector<SpriteAnim> &enemies,
                      const MenuItem &sel, float t) {
    // Panel
    drawRect(w, 720, 208, 552, 512, Pal::BG_DEEP);
    drawRect(w, 720, 208, 1, 512, Pal::BORDER);
    drawRect(w, 1271, 208, 1, 512, Pal::BORDER);
    drawRect(w, 720, 208, 552, 1, Pal::BORDER);
    drawRect(w, 720, 719, 552, 1, Pal::BORDER);

    // Roster preview label
    w.draw(mkText(f, "// ROSTER PREVIEW", 12, Pal::CYAN, 736, 224, true));
    drawRect(w, 736, 246, 528, 1, Pal::BORDER);

    // Determine how many party members active
    int n_players = std::max(1, sel.players);
    if (sel.quit) n_players = 0;
    if (sel.demo) n_players = 2;

    // 4 player cells y=248..430 (h=182), w=138 each
    for (int i = 0; i < 4; ++i) {
        float cx = 720 + (i + 0.5f) * 138;
        float cell_x = 720 + i * 138;
        bool active = (i < n_players);

        sf::Color cell_bg = active
            ? sf::Color(Pal::CYAN.r, Pal::CYAN.g, Pal::CYAN.b, 18)
            : sf::Color(0, 0, 0, 60);
        sf::Color cell_border = active ? Pal::CYAN : Pal::TEXTDIM;
        drawRect(w, cell_x, 248, 138, 182, cell_bg, cell_border, 1);

        // Sprite
        float sy = 248 + 80 + 2.0f * std::sin(t * 2.0f + i * 0.8f);
        sf::Color tint = active ? sf::Color::White : sf::Color(80, 80, 80, 110);
        if ((int)players.size() > i)
            players[i].draw(w, cx, sy, 64, 90, tint);

        // Label
        char lbl[8]; snprintf(lbl, sizeof(lbl), "P%d", i + 1);
        sf::Color lblCol = active ? Pal::CYAN : Pal::TEXTDIM;
        drawTextCentered(w, f, lbl, 13, lblCol, cx, 248 + 182 - 16, true);
    }

    // Hostiles label
    w.draw(mkText(f, "// HOSTILES", 12, Pal::CRIMSON, 736, 442, true));
    drawRect(w, 736, 458, 528, 1, Pal::BORDER);

    // 3x3 enemy grid y=460..710 (h=250)
    float cell_w = 552.0f / 3.0f;       // 184
    float cell_h = 250.0f / 3.0f;       // ~83.33
    for (int i = 0; i < 9; ++i) {
        int col = i % 3, row = i / 3;
        float cx_px = 720 + cell_w * col;
        float cy_px = 460 + cell_h * row;
        drawRect(w, cx_px, cy_px, cell_w, cell_h,
                 sf::Color(Pal::CRIMSON.r, Pal::CRIMSON.g, Pal::CRIMSON.b, 12),
                 Pal::BORDER, 1);

        float sx = cx_px + cell_w / 2.0f;
        float sy = cy_px + cell_h / 2.0f - 6 + 2.5f * std::sin(t * 1.8f + i * 0.5f);
        if (i < (int)enemies.size())
            enemies[i].draw(w, sx, sy, 56, 56);

        char lbl[8]; snprintf(lbl, sizeof(lbl), "E%d", i + 1);
        drawTextCentered(w, f, lbl, 10, Pal::TEXT2, sx, cy_px + cell_h - 10);
    }
}

void drawFooter(sf::RenderWindow &w, sf::Font &f) {
    drawRect(w, 0, 720, WIN_W, 80, Pal::BG_DEEP);
    drawRect(w, 0, 720, WIN_W, 1, Pal::BORDER);
    w.draw(mkText(f,
        "[ UP/DOWN ] Navigate    [ ENTER ] Select    [ ESC ] Quit",
        12, Pal::TEXT2, 24, 750));

    // Credits right-aligned
    sf::Text cr("Abdullah Ismail (24I-0673) | Muhammad Usman (24I-0528)",
                f, 11);
    cr.setFillColor(Pal::TEXTDIM);
    sf::FloatRect cb = cr.getLocalBounds();
    cr.setPosition(WIN_W - cb.width - 24, 752);
    w.draw(cr);

    // Center hint
    drawTextCentered(w, f, "MOUSE CLICK SUPPORTED", 10, Pal::TEXTDIM,
                     640, 760);
}

std::string find_font() {
    const char *cands[] = {
        "assets/font.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        nullptr
    };
    struct stat st;
    for (int i = 0; cands[i]; ++i)
        if (stat(cands[i], &st) == 0) return cands[i];
    return "";
}

} // namespace

int main(int argc, char **argv) {
    g_argv0 = argv[0];
    sf::RenderWindow window(sf::VideoMode(WIN_W, WIN_H),
                            "Chrono Rift — Launcher",
                            sf::Style::Titlebar | sf::Style::Close);
    window.setFramerateLimit(60);

    sf::Font font;
    std::string fp = find_font();
    if (fp.empty() || !font.loadFromFile(fp))
        fprintf(stderr, "[launcher] WARNING: no font found\n");

    std::vector<SpriteAnim> players(4), enemies(9);
    for (int i = 0; i < 4; ++i) {
        players[i].frame_time = 0.10f;
        players[i].load(player_sprite_dir(i));
    }
    for (int i = 0; i < 9; ++i) {
        enemies[i].frame_time = 0.12f;
        enemies[i].load(enemy_sprite_dir(i), enemy_sprite_prefix(i));
    }

    std::string arbiter_path = resolve_arbiter(argv[0]);
    fprintf(stderr, "[launcher] arbiter = %s\n", arbiter_path.c_str());

    int selected = 0;
    int seed = 240673;
    if (argc > 1) seed = std::atoi(argv[1]);

    sf::Clock dt_clk, abs_clk;
    while (window.isOpen()) {
        sf::Event ev;
        while (window.pollEvent(ev)) {
            if (ev.type == sf::Event::Closed) window.close();
            if (ev.type == sf::Event::KeyPressed) {
                if (ev.key.code == sf::Keyboard::Up)
                    selected = (selected - 1 + (int)g_menu.size()) % (int)g_menu.size();
                else if (ev.key.code == sf::Keyboard::Down)
                    selected = (selected + 1) % (int)g_menu.size();
                else if (ev.key.code == sf::Keyboard::Escape)
                    window.close();
                else if (ev.key.code == sf::Keyboard::Enter ||
                         ev.key.code == sf::Keyboard::Return ||
                         ev.key.code == sf::Keyboard::Space) {
                    const MenuItem &it = g_menu[selected];
                    if (it.quit) { window.close(); break; }
                    window.setVisible(false);
                    launch_arbiter(arbiter_path, it, seed);
                    window.setVisible(true);
                    window.requestFocus();
                }
            }
            if (ev.type == sf::Event::MouseButtonPressed &&
                ev.mouseButton.button == sf::Mouse::Left) {
                float mx = ev.mouseButton.x, my = ev.mouseButton.y;
                float item_x = 76, item_w = 608;
                for (int i = 0; i < (int)g_menu.size(); ++i) {
                    float iy = 230 + i * (60 + 8);
                    if (mx >= item_x && mx <= item_x + item_w &&
                        my >= iy && my <= iy + 60) {
                        selected = i;
                        const MenuItem &it = g_menu[selected];
                        if (it.quit) { window.close(); break; }
                        window.setVisible(false);
                        launch_arbiter(arbiter_path, it, seed);
                        window.setVisible(true);
                        window.requestFocus();
                        break;
                    }
                }
            }
        }

        float dt = dt_clk.restart().asSeconds();
        for (auto &a : players) a.update(dt);
        for (auto &a : enemies) a.update(dt);
        float t = abs_clk.getElapsedTime().asSeconds();

        drawBackground(window, t);
        drawTopBar(window, font, seed, t);
        drawTitleZone(window, font, t);
        drawMenuColumn(window, font, selected);
        drawPreviewPanel(window, font, players, enemies, g_menu[selected], t);
        drawFooter(window, font);

        window.display();
    }
    return 0;
}
