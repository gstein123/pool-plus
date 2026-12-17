// Pool+ 9-ball: 9-ball rules and a computer opponent for the pool minigame (NineBall until Pool+ 3.0).
// src\PoolPlus.cpp calls these; everything else in src\nineball\ is the feature's own.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>

#include <vise.hpp>

namespace poolplus::nineball {

// Reads [game], [nineball], [ai], [rules], [research], [debug] from ini and binds to the host. Before the first tick.
void attach(const vise::Host& host, HMODULE module, const std::wstring& ini);
// Each script tick.
void VISE_CALL tick(void* user, double dt);
// The keys that choose 8-ball and 9-ball ([game] key_8ball, key_9ball), 0 = none.
void keys(int& key8, int& key9);
// Switch the feature off from a tick (natives allowed): a followed game is left, then detach().
void stop(const char* why);
// From the plugin's shutdown (no natives): breakpoints off, mailbox and pad closed, host forgotten.
void detach();
// vodkafix: a pool game is being followed (8-ball or 9-ball). From a tick.
bool inPoolGame();

}  // namespace poolplus::nineball
