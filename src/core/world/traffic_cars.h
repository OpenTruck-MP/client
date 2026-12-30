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
