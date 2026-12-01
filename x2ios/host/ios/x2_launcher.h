#ifndef X2_LAUNCHER_H
#define X2_LAUNCHER_H

#import <UIKit/UIKit.h>

/* The settings screen before the game (x2/launcher.json in the app bundle,
 * written by tools/shell_settings.py).  Shows it in window, puts the chosen
 * values into the environment when the player taps Start, then calls start.
 * X2_LAUNCHER=0 skips the screen and applies the saved choices at once;
 * X2_SAVED_CHOICES=0 starts from the tested defaults.  A variable already in
 * the environment (Documents/x2_env.txt, a debugger launch) is shown but kept. */
void x2_launcher_run(UIWindow *window, void (^start)(void));

#endif
