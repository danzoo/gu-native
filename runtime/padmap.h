// Mapping any controller: runtime/padmap.c
#pragma once
#include <stdbool.h>

#include <SDL3/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif
#define PADMAP_MAX 8
#define PADMAP_SCHEMES 8    // the sets of mappings gamepad_mappings.txt holds ([name] lines)
#define PADMAP_SCHEME_NAME 64
// the SDL main thread (runtime/host_input.c)
void padmap_init(void);    // the mappings kept from before
void padmap_poll(void);    // each input update
bool padmap_custom(SDL_JoystickID id);  // this controller was mapped by the player (a mapping says by position)
// any thread: being mapped now, so its buttons are neither the game's nor the menu's
bool padmap_active(void);
// the settings menu's. Each frame on its pages it says padmap_watch(): the list is kept fresh, and leaving the pages
// by any way (Back, closing the menu) ends the mapping
void padmap_watch(void);
int padmap_list(char names[][64], bool *custom, int max);
void padmap_begin(int index);
int padmap_step(void);  // PADMAP_REST first, then 0 .. padmap_steps() - 1, then padmap_steps(): done
#define PADMAP_REST (-1)
int padmap_steps(void);
const char *padmap_step_title(int step);  // English: settings_text translates it
void padmap_continue(void);  // rest: everything was moved once and let go
void padmap_skip(void);
void padmap_back(void);
void padmap_save(void);
void padmap_cancel(void);
void padmap_forget(int index);  // back to what SDL makes of it, the next time the game starts
// the sets of mappings ([name] lines in gamepad_mappings.txt): the menu's rows switch between them at once. The first
// is "Default": the lines before any [name], or the whole file of one with none. A mapping made goes into the set in use.
int padmap_schemes(char names[][PADMAP_SCHEME_NAME], int max);
int padmap_scheme_active(void);
void padmap_scheme_use(int index);       // applied on SDL's thread (padmap_poll); host_input reopens its controllers
int padmap_serial(void);                 // each change of what SDL was given (a switch, a save, a forget)
bool padmap_scheme_new(const char *name);  // an empty set, made the one in use; false: the name is taken, or 8 already
void padmap_scheme_drop(int index);      // its lines out of the file (not "Default", the first)
#ifdef __cplusplus
}
#endif
