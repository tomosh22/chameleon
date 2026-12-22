#include "logic.h"

int g_table[4] = {1, 1, 1, 1};
Player* g_player = nullptr;

const Player* advance()
{
    if (g_player == nullptr) {
        g_player = new Player{0, 3};
    }
    g_player->score += g_table[g_player->score % 4];
    return g_player;
}

int lives_of(const Player* player)
{
    return player->lives;
}

int mark()
{
    return 1;
}
