// assets.h - Sprite loading and animation for the game UI
// Looks up assets relative to multiple directories so it works
// from both the repo root and the build/ directory.
#pragma once

#include <SFML/Graphics.hpp>
#include <map>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <cstdio>
#include <cmath>
#include <algorithm>

// Try to find a file by checking multiple base directories
inline std::string asset_resolve(const std::string &rel) {
    static const char *bases[] = {
        ".", "..", "../..", "./build", "./assets", nullptr
    };
    for (int i = 0; bases[i]; ++i) {
        std::string full = std::string(bases[i]) + "/" + rel;
        struct stat st;
        if (stat(full.c_str(), &st) == 0) return full;
    }
    return rel;
}

// Cache textures so we only load each one once
struct TextureCache {
    std::map<std::string, sf::Texture> textures;

    sf::Texture *get(const std::string &path) {
        auto it = textures.find(path);
        if (it != textures.end()) return &it->second;
        std::string full = asset_resolve(path);
        sf::Texture t;
        if (!t.loadFromFile(full)) return nullptr;
        t.setSmooth(false);
        auto ins = textures.emplace(path, std::move(t));
        return &ins.first->second;
    }
};

// Animated sprite with multiple frames
struct SpriteAnim {
    std::vector<sf::Texture> frames;
    float frame_time = 0.10f;
    int   current = 0;
    float elapsed = 0;

    // Load frames named prefix_00.png, prefix_01.png, etc. from a directory
    bool load(const std::string &dir, const std::string &prefix = "idle",
              int max_search = 32) {
        frames.clear();
        int consecutive_misses = 0;
        const int max_gap = 5;
        for (int i = 0; i < max_search; ++i) {
            char buf[64]; snprintf(buf, sizeof(buf), "%s_%02d.png", prefix.c_str(), i);
            std::string full = asset_resolve(dir + "/" + buf);
            sf::Texture t;
            if (!t.loadFromFile(full)) {
                consecutive_misses++;
                if (!frames.empty() && consecutive_misses > max_gap) break;
                continue;
            }
            consecutive_misses = 0;
            t.setSmooth(false);
            frames.push_back(std::move(t));
        }
        return !frames.empty();
    }

    // Advance animation timer
    void update(float dt) {
        if (frames.size() < 2) return;
        elapsed += dt;
        while (elapsed >= frame_time) {
            elapsed -= frame_time;
            current = (current + 1) % (int)frames.size();
        }
    }

    // Draw the sprite centered at (cx, cy), scaled to fit max_w x max_h
    void draw(sf::RenderWindow &w, float cx, float cy, float max_w, float max_h,
              sf::Color tint = sf::Color::White) const {
        if (frames.empty()) return;
        const sf::Texture &t = frames[current % frames.size()];
        sf::Vector2u sz = t.getSize();
        if (sz.x == 0 || sz.y == 0) return;
        float sx = max_w / (float)sz.x;
        float sy = max_h / (float)sz.y;
        float s = std::min(sx, sy);
        if (s < 1.5f && s > 0.0f) {
            s = std::min(sx, sy);
        }
        sf::Sprite spr(t);
        spr.setScale(s, s);
        spr.setOrigin(sz.x / 2.0f, sz.y / 2.0f);
        spr.setPosition(cx, cy);
        spr.setColor(tint);
        w.draw(spr);
    }
};

// Map player local_id to sprite folder
inline std::string player_sprite_dir(int local_id) {
    char b[32]; snprintf(b, sizeof(b), "assets/sprites/player%d", local_id + 1);
    return b;
}

// Map enemy local_id to sprite folder
inline std::string enemy_sprite_dir(int local_id) {
    static const char *map[] = {
        "assets/sprites/enemy1",
        "assets/sprites/enemy2",
        "assets/sprites/charizard",
        "assets/sprites/peppino",
        "assets/sprites/enemy5",
        "assets/sprites/enemy6",
        "assets/sprites/enemy7",
        "assets/sprites/enemy8",
        "assets/sprites/enemy9",
    };
    int i = local_id;
    if (i < 0) i = 0;
    if (i > 8) i = 8;
    return map[i];
}

// Get the sprite filename prefix for each enemy type
inline std::string enemy_sprite_prefix(int local_id) {
    if (local_id == 2) return "charizard";
    return "idle";
}
