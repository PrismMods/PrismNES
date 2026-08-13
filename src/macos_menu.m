/* PrismNES - native macOS menu bar and file dialogs.
 *
 * SDL gives us a window but no menu bar, so this file builds a real NSMenu and
 * turns each item into an SDL user event. The frontend stays platform neutral:
 * it just receives events. */

#import <Cocoa/Cocoa.h>
#include <SDL.h>

#include "menu.h"

static Uint32 g_menu_event = (Uint32)-1;

static void post(int command)
{
    if (g_menu_event == (Uint32)-1) return;
    SDL_Event e;
    SDL_zero(e);
    e.type = g_menu_event;
    e.user.code = command;
    SDL_PushEvent(&e);
}

@interface PrismMenuTarget : NSObject
- (void)fire:(id)sender;
@end

@implementation PrismMenuTarget
- (void)fire:(id)sender { post((int)[(NSMenuItem *)sender tag]); }
@end

static PrismMenuTarget *g_target = nil;

static void add_item(NSMenu *menu, NSString *title, NSString *key,
                     NSEventModifierFlags mods, int command)
{
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title
                                                  action:@selector(fire:)
                                           keyEquivalent:key];
    [item setTarget:g_target];
    [item setTag:command];
    if (mods) [item setKeyEquivalentModifierMask:mods];
    [menu addItem:item];
}

void prism_menu_init(Uint32 sdl_user_event)
{
    g_menu_event = sdl_user_event;
    g_target = [[PrismMenuTarget alloc] init];

    NSMenu *bar = [[NSMenu alloc] init];
    [NSApp setMainMenu:bar];

    /* Application menu */
    NSMenuItem *app_item = [[NSMenuItem alloc] init];
    [bar addItem:app_item];
    NSMenu *app_menu = [[NSMenu alloc] init];
    [app_item setSubmenu:app_menu];
    add_item(app_menu, @"About PrismNES", @"", 0, MENU_ABOUT);
    [app_menu addItem:[NSMenuItem separatorItem]];
    add_item(app_menu, @"Quit PrismNES", @"q", NSEventModifierFlagCommand, MENU_QUIT);

    /* File */
    NSMenuItem *file_item = [[NSMenuItem alloc] init];
    [bar addItem:file_item];
    NSMenu *file = [[NSMenu alloc] initWithTitle:@"File"];
    [file_item setSubmenu:file];
    add_item(file, @"Open ROM...", @"o", NSEventModifierFlagCommand, MENU_OPEN_ROM);
    [file addItem:[NSMenuItem separatorItem]];
    add_item(file, @"Import Save RAM...", @"i", NSEventModifierFlagCommand, MENU_IMPORT_SAVE);
    add_item(file, @"Export Save RAM...", @"e", NSEventModifierFlagCommand, MENU_EXPORT_SAVE);
    [file addItem:[NSMenuItem separatorItem]];
    add_item(file, @"Save State", @"s", NSEventModifierFlagCommand, MENU_SAVE_STATE);
    add_item(file, @"Load State", @"l", NSEventModifierFlagCommand, MENU_LOAD_STATE);
    add_item(file, @"Save State As...", @"s",
             NSEventModifierFlagCommand | NSEventModifierFlagShift, MENU_SAVE_STATE_AS);
    add_item(file, @"Load State From...", @"l",
             NSEventModifierFlagCommand | NSEventModifierFlagShift, MENU_LOAD_STATE_FROM);

    /* Emulation */
    NSMenuItem *emu_item = [[NSMenuItem alloc] init];
    [bar addItem:emu_item];
    NSMenu *emu = [[NSMenu alloc] initWithTitle:@"Emulation"];
    [emu_item setSubmenu:emu];
    add_item(emu, @"Pause / Resume", @"p", NSEventModifierFlagCommand, MENU_PAUSE);
    add_item(emu, @"Frame Advance", @"f", NSEventModifierFlagCommand, MENU_FRAME_ADVANCE);
    add_item(emu, @"Reset", @"r", NSEventModifierFlagCommand, MENU_RESET);
    add_item(emu, @"Power Cycle", @"r",
             NSEventModifierFlagCommand | NSEventModifierFlagShift, MENU_POWER);
    [emu addItem:[NSMenuItem separatorItem]];
    add_item(emu, @"Mute", @"m", NSEventModifierFlagCommand, MENU_MUTE);

    /* Debug */
    NSMenuItem *dbg_item = [[NSMenuItem alloc] init];
    [bar addItem:dbg_item];
    NSMenu *dbg = [[NSMenu alloc] initWithTitle:@"Debug"];
    [dbg_item setSubmenu:dbg];
    add_item(dbg, @"Show CPU State", @"", 0, MENU_CPU_STATE);
    add_item(dbg, @"Console Help", @"", 0, MENU_CONSOLE_HELP);
    [dbg addItem:[NSMenuItem separatorItem]];
    add_item(dbg, @"Enter Game Genie Code...", @"g", NSEventModifierFlagCommand, MENU_GAME_GENIE);
    add_item(dbg, @"Run 6502 Code...", @"j", NSEventModifierFlagCommand, MENU_EXEC_CODE);

    /* View */
    NSMenuItem *view_item = [[NSMenuItem alloc] init];
    [bar addItem:view_item];
    NSMenu *view = [[NSMenu alloc] initWithTitle:@"View"];
    [view_item setSubmenu:view];
    add_item(view, @"1x", @"1", NSEventModifierFlagCommand, MENU_SCALE_1);
    add_item(view, @"2x", @"2", NSEventModifierFlagCommand, MENU_SCALE_2);
    add_item(view, @"3x", @"3", NSEventModifierFlagCommand, MENU_SCALE_3);
    add_item(view, @"4x", @"4", NSEventModifierFlagCommand, MENU_SCALE_4);
}

/* ------------------------------------------------------------- dialogs */

bool prism_open_panel(const char *title, const char *ext, char *out, size_t out_len)
{
    @autoreleasepool {
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        [panel setTitle:[NSString stringWithUTF8String:title]];
        [panel setCanChooseFiles:YES];
        [panel setCanChooseDirectories:NO];
        [panel setAllowsMultipleSelection:NO];
        if (ext && *ext)
            [panel setAllowedFileTypes:@[[NSString stringWithUTF8String:ext]]];
        if ([panel runModal] != NSModalResponseOK) return false;
        const char *path = [[[panel URLs] firstObject] fileSystemRepresentation];
        if (!path) return false;
        snprintf(out, out_len, "%s", path);
        return true;
    }
}

bool prism_save_panel(const char *title, const char *suggested, char *out, size_t out_len)
{
    @autoreleasepool {
        NSSavePanel *panel = [NSSavePanel savePanel];
        [panel setTitle:[NSString stringWithUTF8String:title]];
        if (suggested && *suggested)
            [panel setNameFieldStringValue:[NSString stringWithUTF8String:suggested]];
        if ([panel runModal] != NSModalResponseOK) return false;
        const char *path = [[panel URL] fileSystemRepresentation];
        if (!path) return false;
        snprintf(out, out_len, "%s", path);
        return true;
    }
}

bool prism_text_prompt(const char *title, const char *message, char *out, size_t out_len)
{
    @autoreleasepool {
        NSAlert *alert = [[NSAlert alloc] init];
        [alert setMessageText:[NSString stringWithUTF8String:title]];
        [alert setInformativeText:[NSString stringWithUTF8String:message]];
        [alert addButtonWithTitle:@"OK"];
        [alert addButtonWithTitle:@"Cancel"];
        NSTextField *field = [[NSTextField alloc]
            initWithFrame:NSMakeRect(0, 0, 320, 24)];
        [alert setAccessoryView:field];
        [[alert window] setInitialFirstResponder:field];
        if ([alert runModal] != NSAlertFirstButtonReturn) return false;
        snprintf(out, out_len, "%s", [[field stringValue] UTF8String]);
        return true;
    }
}

void prism_message(const char *title, const char *body)
{
    @autoreleasepool {
        NSAlert *alert = [[NSAlert alloc] init];
        [alert setMessageText:[NSString stringWithUTF8String:title]];
        [alert setInformativeText:[NSString stringWithUTF8String:body]];
        [alert addButtonWithTitle:@"OK"];
        [alert runModal];
    }
}

void prism_set_title(const char *title)
{
    @autoreleasepool {
        [[NSApp mainWindow] setTitle:[NSString stringWithUTF8String:title]];
    }
}
