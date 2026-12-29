// Reading the game's own AI cars (traffic.cpp, docs/09 "Car fields"), shared by the dump commands and the sender (traffic_send.cpp).
#pragma once
#include <stdint.h>

#include "../game.h"

constexpr int MAX_CARS = 128;

struct game_car {
    void *vehicle;
    uint64_t entry_flags;
    uint32_t id;
    uint8_t mode;
    int32_t type;
    uint32_t lights, model_flags;
    void *model, *def;
    game::placement_t place;
    float box[6];
};
bool traffic_read_car(void *vehicle, game_car *car);  // false: not a traffic_ai_vehicle_t (or unreadable)
int traffic_read_cars(game_car *out, int max);       // the manager's own list; -1 = no manager (no profile loaded)
void traffic_car_world(const game_car &car, double world[3]);

// A received car's trailer poses on its owner's clock (traffic_ai_trailer.cpp; traffic_recv.cpp keeps one per car)
constexpr int TRAILER_KEYS = 8;
struct trailer_track {                        // a received car's trailer poses on its owner's clock
    struct key {
        double t;
        int n;
        game::placement_t place[3];
    } keys[TRAILER_KEYS];
    int count;
};
void trailer_track_add(trailer_track &tr, double t, int n, const game::placement_t *places);
void trailer_track_shift(trailer_track &tr, double ms);
int trailer_track_sample(const trailer_track &tr, double t, game::placement_t *out);  // trailer count (0 = none known)
