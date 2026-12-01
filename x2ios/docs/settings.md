# Settings

Before the game starts, a settings screen lists the settings this app supports; tap **Play** (or **Play** at the top right) to start the game. The settings are in three groups, **Display**, **Controls** and **Performance**, all on one screen; switches and segmented choices change in place, with no second-level pages.

- [Tested defaults](#tested-defaults)
- [Display](#display): [Performance overlay](#performance-overlay), [Show status bar](#show-status-bar)
- [Controls](#controls): [Touch controls](#touch-controls)
- [Performance](#performance): [Sound](#sound), [Reset to tested defaults](#reset-to-tested-defaults)
- [Settings in a file](#settings-in-a-file)
- [For developers: where the settings list comes from](#for-developers-where-the-settings-list-comes-from)

## Tested defaults

Each game comes with the settings it was tested with: the defaults of the generic settings are in `host/settings.tsv`, and a game can change them in `[shell.defaults]` of its own profile; those are the values the settings screen shows the first time.

When you change a setting and tap Play, the app remembers your choice, also when a later build ships other defaults. A setting you never changed is not stored and follows the defaults of the build you have, so better settings found for a newer build reach you without doing anything.

## Display

### Performance overlay

**Frame rate** (the default) shows the frame rate and a frame-time graph in a corner; **Detailed** adds CPU, GPU and memory; **Off** shows nothing. During play, a tap switches between frame rate and detailed, and a long press pauses sampling (only a PERF button stays; tap it to resume).

### Show status bar

Off by default: the game is full screen, with the status bar and the home indicator hidden. On shows the time, battery and so on.

## Controls

### Touch controls

**On-screen buttons** (the default) lays an Xbox-style set of controls over the picture: left and right sticks, D-pad, ABXY, bumpers and triggers; dragging on empty space outside the controls works as the right stick. **System virtual controller** uses the virtual game controller built into iOS. **Off** shows no touch controls. While a physical controller is connected the touch controls hide themselves, and they come back when it disconnects.

## Performance

### Sound

On by default. Off creates no audio output, which is useful as a comparison when tracking down a problem.

### Reset to tested defaults

Sets every setting back to its tested default; after you tap Play, the choices remembered before are cleared and the build's defaults apply from then on. Settings fixed by `x2_env.txt` are not affected.

## Settings in a file

A line `KEY=VALUE` in `Documents/x2_env.txt` (in the Files app, under the app's name) sets that setting. The settings screen shows it greyed out and unchangeable, and the file's value wins over your choice and the default. Close the app fully and open it again after editing the file.

| Setting | Variable | Values |
|---|---|---|
| Performance overlay | `X2_PERF_OVERLAY` | `fps` frame rate, `1` detailed, `0` off |
| Show status bar | `X2_STATUS_BAR` | `1`, `0` |
| Touch controls | `X2_VIRTUAL_PAD` | `1` on-screen buttons, `gc` system virtual controller, `0` off |
| Sound | `X2_AUDIO_BACKEND` | `coreaudio`, `none` |
| Skip the settings screen | `X2_LAUNCHER` | `0`: start the game at once with the remembered choices |
| Ignore remembered choices | `X2_SAVED_CHOICES` | `0`: start from the tested defaults (for automated benchmarks; see `profiles/<game>/bench.json`); the remembered choices stay as they are |

Diagnostic switches (`X2_GPU_PASS_PROFILE`, `X2_PERF_CAPTURE` and others) do not appear on the settings screen; they can only be written into this file.

## For developers: where the settings list comes from

When an IPA is built, `tools/shell_settings.py` merges `host/settings.tsv` (generic settings, with no game-specific cases) and the `[shell]` table of the game's profile into `x2/launcher.json` in the app package; the host's settings screen (`host/ios/x2_launcher.m`) reads only that list and knows no particular game. A profile can:

```toml
[shell.defaults]          # change the tested defaults of generic settings
X2_PERF_OVERLAY = "0"

[[shell.setting]]         # add a setting of this game's own
variable = "X2_EXAMPLE"
kind = "choice"           # toggle (values "<on>/<off>"), choice ("value=label,..."), range ("low:high:step")
values = "0=Off,1=On"
default = "0"
section = "Display"
label = "Example"
note = "the line shown under the name on the settings screen"
```

Every setting ends up as an environment variable, set before the game starts and read by the host or the runtime. Two other ways of taking effect, rewriting the game's own graphics configuration file and changing memory after the game's parameter tables load, are not done yet (the plan is in `docs/handoff.md`).
