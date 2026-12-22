#pragma once

// The program makes one Player on the heap and keeps it. main.cpp and logic.cpp both include this file.
struct Player {
    int score;
    int lives;
};

const Player* advance();  // one more point for the one player
int lives_of(const Player* player);
int mark();  // which version of logic.cpp runs
