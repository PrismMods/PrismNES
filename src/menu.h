/* PrismNES - platform menu interface.
 *
 * The frontend never talks to Cocoa directly; it receives menu commands as SDL
 * user events and calls these dialog helpers. A non-macOS build can supply the
 * same six functions and get the same behaviour. */
#ifndef PRISM_MENU_H
#define PRISM_MENU_H

#include <stdbool.h>
#include <stddef.h>
#include <SDL.h>

enum {
    MENU_ABOUT = 1,
    MENU_QUIT,
    MENU_OPEN_ROM,
    MENU_IMPORT_SAVE,
    MENU_EXPORT_SAVE,
    MENU_SAVE_STATE,
    MENU_LOAD_STATE,
    MENU_SAVE_STATE_AS,
    MENU_LOAD_STATE_FROM,
    MENU_PAUSE,
    MENU_FRAME_ADVANCE,
    MENU_RESET,
    MENU_POWER,
    MENU_MUTE,
    MENU_CPU_STATE,
    MENU_CONSOLE_HELP,
    MENU_GAME_GENIE,
    MENU_EXEC_CODE,
    MENU_SCALE_1,
    MENU_SCALE_2,
    MENU_SCALE_3,
    MENU_SCALE_4,
};

void prism_menu_init(Uint32 sdl_user_event);
bool prism_open_panel(const char *title, const char *ext, char *out, size_t out_len);
bool prism_save_panel(const char *title, const char *suggested, char *out, size_t out_len);
bool prism_text_prompt(const char *title, const char *message, char *out, size_t out_len);
void prism_message(const char *title, const char *body);
void prism_set_title(const char *title);

#endif /* PRISM_MENU_H */
