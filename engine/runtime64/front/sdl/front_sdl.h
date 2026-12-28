// The desktop front end on SDL3 (front.h): what the backends' SDL windows share (nvn/vulkan/device.c has its own
// window; on macOS front_sdl_metal.m makes it).
#pragma once
#include <SDL3/SDL.h>

#include "../../front.h"

SDL_Window *ui_window(void);                       // the backend's window
void input_handle_event(const SDL_Event *e);       // (main thread) every event the window gets
bool input_user_blocked(const SDL_Event *e);       // nx.py play --replay: the player's keys / mouse / pads off
// LAS's start screen and overlay menu hooks (none yet)
bool menu_handle_event(const SDL_Event *e);
void menu_apply_window_requests(SDL_Window *w);
void rt_window_icon(SDL_Window *w);
