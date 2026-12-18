# Banana-Zero

**Congratulations on your new Banana-Zero.** You now own a neural rendering subwoofer for your eyeballs. It does not
move air. It moves pixels, gently, in the direction NVIDIA's DLSS Neural Rendering model thinks they should go.

In plain words: Banana-Zero runs NVIDIA's DLSS Neural Rendering (NR) model inside DirectX 12 games that already use
DLSS. Every time the game finishes its own DLSS Super Resolution (SR) or Ray Reconstruction (RR) pass, the NR model
gets one more go at that same frame, at display resolution, and the result goes back into the game's picture. Press
`End` in game for a menu with sliders; the picture follows a slider while you drag it.

**RTX 50 series only.** NVIDIA's model does not run on anything older. We checked. It sulks.

This is a hobby project and it would love some company. See [Help wanted](#help-wanted).

## What's in the box

The release zip ([Releases](https://github.com/swaggypatrol/Banana-Zero/releases)) contains:

| File | What it does |
|---|---|
| `dxgi.dll` | The main unit. Stands in for Windows' own `dxgi.dll`, passes everything through, and runs the NR pass and the menu |
| `banana.nvngx.dll` | The crossover. A tiny bridge the NR model is called through (more on why [below](#how-it-works)) |
| `README.md`, `LICENSE.txt`, `THIRD_PARTY_NOTICES.txt` | The paperwork. Please read the paperwork |

**Not in the box:** `nvngx_dlssnr.dll`, the NR model itself (about 166 MB for 310.8.0.0 or 266 MB for 310.9.16.0;
its file properties say "NVIDIA DLSSNR"). Supply the version you want to use; you do not need both.
It is NVIDIA's and not ours to hand out, so you bring your own, the way you bring your own room to a speaker.

## Specifications

| | |
|---|---|
| GPU | GeForce RTX 50 series |
| API | DirectX 12 |
| Game must have | DLSS Super Resolution or Ray Reconstruction switched on |
| Model | `nvngx_dlssnr.dll`, supplied by you |
| Game tests | RTX 5090, driver 32.0.16.1742, Windows 11, model file 310.8 |
| New-model standalone tests | RTX 5090, driver 621.01, model 310.9.16.0, presets 1 and 2; see [compatibility notes](docs/DLSSNR_COMPATIBILITY.md) |
| Frequency response | One frame in, the same frame out |
| Crossover point | Right after DLSS, before tone mapping, the HUD and frame generation |
| Distortion | Each pixel moves at most 1 EV brighter or darker by default. Hard limit, not a suggestion |

### Tested games

| Game | Put the files in | DLSS the game uses |
|---|---|---|
| The Witcher 3 (Epic, DX12) | `<game folder>\bin\x64_dx12\`, next to `witcher3.exe` | Ray Reconstruction + Frame Generation, through Streamline |
| The Last of Us Part II Remastered | The game's root folder, next to `tlou-ii.exe` | Super Resolution + Frame Generation, through Streamline |
| Resident Evil Requiem (Steam) | The game's root folder, next to `re9.exe`, with [REFramework](#re-engine-games-and-reframework) | Ray Reconstruction + Frame Generation, through Streamline |
| Gears of War E-Day | `<game folder>\FairlightConcept\Binaries\Win64\`, next to `GoWEDay-Steam.exe`. Ships EasyAntiCheat: see [Anti-cheat](#anti-cheat) | Super Resolution, plus Frame Generation through Streamline |
| Grand Theft Auto V Enhanced | The game's root folder, next to `GTA5_Enhanced.exe`. Ships BattlEye: see [Anti-cheat](#anti-cheat) | Super Resolution + Frame Generation, through Streamline |

Other DX12 games with DLSS should work the same way in principle. "In principle" is doing some heavy lifting in that
sentence; please report back.

## Installation

Like any good sub, placement matters.

1. Close the game.
2. Find the folder that holds the game's main `.exe` (see the table above).
3. Already have a `dxgi.dll` in there (ReShade, OptiScaler and friends)? Rename it to something like `dxgi.dll.bak`.
   Two `dxgi.dll`s cannot share one folder, and Banana-Zero does not chain to another one.
4. Copy in `dxgi.dll` and `banana.nvngx.dll` from the same zip, plus your own `nvngx_dlssnr.dll`.
5. Start the game with DLSS on. A small **green square** in the bottom-right corner for a few seconds means NR is
   running. That is the power LED. Enjoy the power LED.

### RE Engine games and REFramework

Resident Evil Requiem closes itself a few seconds after it starts whenever a DLL like ours is in its folder, even with
NR switched off: that is the game's tamper check, not Banana-Zero. Install
[REFramework](https://github.com/praydog/REFramework) next to it (its `dinput8.dll`), which switches that check off.
REFramework then runs every DLL of the game's folder from copies in a `_storage_` folder; put Banana-Zero's files and
`dlssnr.ini` in the game's root folder all the same. Banana-Zero's menu works alongside REFramework's.

**Upgrading:** replace both DLLs together (they check that they come from the same build). Keep `dlssnr.ini`.
Coming from v0.1.1 or older? Style and the Model sliders never reached the model there, so whatever you set them to
did nothing. From v0.1.2 they work, and those old settings take effect. If the picture looks different after the
upgrade, right-click Style and the Model sliders to hand them back to the model.

**Uninstalling:** delete `dxgi.dll`, `banana.nvngx.dll`, `dlssnr.ini`, `dlssnr.log` and `dlssnr.prev.log` from the
game folder, and `%LOCALAPPDATA%\Banana-Zero\<the game's exe name>` if it is there (the menu's own copy of
`dlssnr.ini`, which a later install would read); the rest of `%LOCALAPPDATA%\Banana-Zero` optionally. Banana-Zero
never modifies a single file of the game.

### Anti-cheat

Banana-Zero's DLLs are not signed, and anti-cheat software may refuse them, or flag the account that loaded them.
Gears of War E-Day ships EasyAntiCheat; Banana-Zero was tested in its campaign only. Grand Theft Auto V Enhanced ships
BattlEye. Never take Banana-Zero into an online mode, GTA Online included, and don't use it in a game whose rules
forbid it.

### Break-in period

There is none. It sounds its best on day one. We just always wanted to write that.

## The in-game menu

Press **`End`**. The menu only opens while the game is actually running DLSS, so not in the main menu. Close it with
`End` again, `Esc`, or the Close menu button.

- While the menu is open the game gets no mouse input, and in most games no keyboard input either (in Gears of War
  E-Day the keys you press reach the game as well). It gets it all back when the menu closes.
- Holding a key or a mouse button as the menu opens (`End` itself counts)? That device stays the game's until you let
  go, so the game sees the release and you don't keep walking. After ten seconds the menu takes it anyway, and a game
  that reads raw input, like GTA V, may then treat that key as held until you press it again.
- **Sliders apply while you drag**: the picture follows the mouse, step by step. No Apply button. We trust you.
- **Right-click a slider** to put it back to its default. `Ctrl`+click to type a number.
- A **hollow slider** means "not set, the model uses its own default". Click or drag it to take over; right-click to
  hand it back.
- Everything is saved to `dlssnr.ini` next to `dxgi.dll`, a second after the last change and when the menu closes.
  Only the keys you changed are written; your own comments and lines in the file stay put. Edit the file by hand while
  the game runs and it is picked up too. If the menu cannot write that file (in GTA V something holds it open while
  the game runs), it saves a copy in `%LOCALAPPDATA%\Banana-Zero` instead, and from the next start on that copy is
  the file to edit (see [dlssnr.ini](#dlssnrini)).
- The status line at the top reads like `3840x2160 RR HDR   NR's own processing 0.22 ms on the GPU, the model 7.17 ms`:
  resolution, which DLSS the game uses, HDR or not, and the GPU time of the NR pass apart from the model's (the encode,
  the white balance and the composite) next to the model's own. Below it, what holds NR back, if anything (A/B, off,
  frozen). The counts and versions are under Diagnostics on the Compare page.
- Four pages: **Picture**, **Model**, **Compare** and **Settings**. The rarely needed parts are folded.

### The top row

| Control | What it does |
|---|---|
| **NR on** | The master power switch. Off means the game runs exactly as if Banana-Zero were a plain pass-through |
| **A/B: show original** | Shows the untouched picture until you click again. Not saved. The best tool in the box |
| **Freeze frame** | Every frame reuses one captured frame, so every slider is judged on the same picture. Closing the menu unfreezes |

### Picture

Three knobs. For most people, three knobs is plenty. Under them, Model input size (see
[Model input size](#model-input-size-experimental)).

| Control | Range | What it does |
|---|---|---|
| **Strength** | 0 to 1.5, default 1 | How much of the model's change lands on screen. **0 is bit-for-bit what DLSS made** with overlays off. At zero the model runs only for the preview, overlays and diagnostics. Raising Strength again resets its history after a bypass. 1 applies the full change and 1.5 adds half again |
| **Colour** | 0 to 1.5, default 1 | How much of the model's colour change comes along. 0 keeps the game's own colours and takes only brightness |
| **Style** | Standard, Natural, Cinematic | The model's three built-in styles. NVIDIA has not documented what they do, so audition them. Takes effect on the next frame |

### Model: weights, masks and strengths

Open **Model** directly in the tab bar; these controls are not hidden inside Advanced. You only need the two
Banana-Zero DLLs alongside your existing model DLL: no supplied or hand-edited INI is needed. Menu changes apply
automatically and create/update the settings file after a short idle or when the menu closes. **Reset model controls**
restores the model parameters (including Style), while leaving HDR/composite settings and keys alone.

The model's own knobs. NVIDIA has not documented any of them. What they feed and where comes from taking the
model's DLL apart; what they look like is our best guess from their names. Each one takes effect on the next frame,
so you see it while you drag. Style, Local structure, Local tone, Auto mask and Skin structure also restart the
model's memory of earlier frames at every step, so the picture looks a touch rougher while you drag them and for a
frame or two after you let go.

| Control | Range | Our best guess |
|---|---|---|
| **Model intensity** | 0 to 1 | Blends the model's result back towards its input, inside the model. Much the same job as Strength, which does it on the HDR frame and goes further, so leave this at 1 |
| **Local structure** | 0 to 1.5 | Fine texture and small light-and-shade detail |
| **Local tone** | 0 to 1.5 | Local contrast |
| **Model weights** | dropdown: DLL default, HT (1), CC Small FP8 (2) | On 310.9.16.0, switching once keeps both models in VRAM until the output size changes or the game shuts down. Switching back reuses the feature and resets its history. New creations still wait 30 evaluations and count towards the limit of 64. Right-click restores DLL default (CC Small FP8). Later DLLs carrying both weight sets are marked unverified and rebuild on changes. 310.8 has HT only |
| **Auto mask** | Off, On | Lets the model pick out skin by itself, so that Skin structure can treat it apart from everything else. **Combine**, in Depth and sky, says how it works with the sky sliders. With a sky slider in use it is disabled on 310.8; on 310.9.16.0 and later it stays usable unless Combine is set to \"Sky mask only\" |
| **Skin structure** | follows local structure, or 0 to 1.5 | Texture on skin. Only does anything with Auto mask on (greyed out otherwise). Turn it down for less texture on faces |

### Advanced image processing

On **Picture**, **Advanced (rarely needed)** holds HDR encode and composite controls.

*HDR encode.* The Witcher 3 and TLOU2 hand DLSS linear HDR values with no upper limit, even with Windows in SDR mode
(GTA V hands it linear HDR too), but the model expects a finished-looking picture. So Banana-Zero shows it a
stand-in: the frame divided by a **white point**, encoded like a display would, with highlights above the white point
folded into a smooth **shoulder**.

| Control | Range | What it does |
|---|---|---|
| **White point from** | Auto, Game exposure, Manual, Scene meter | What counts as "white". Auto (default) uses the game's exposure when the game provides it (TLOU2 and GTA V do) and meters the scene when it does not (Witcher 3). It decides every frame: GTA V provides none on some of its own screens, such as around its pause menu and when you quit, so Auto meters those frames. Each switch restarts the model's memory of earlier frames, once. The scene meter follows a brighter scene within about a second and a darker one over several, and lets the scene's brightness wander by a quarter of an EV without following it, so the picture does not breathe as you drive or look around |
| **White point (EV)** | -2 to +2, default 0 | Shifts the white point. +1 hands the model a picture one stop darker |
| **Highlight shoulder** | 0.50 to 0.90, default 0.70 | Where highlight compression starts, as a fraction of the white point |

*Composite.* How the model's answer goes back into the real frame.

| Control | Range | What it does |
|---|---|---|
| **Max gain (EV)** | 0 to 1.5, default 1 | The hard limit on how far any one pixel may move. Bright specks, noise or white fringes? Lower this first |
| **Model white balance** | 0 to 1, default 0 | How much of the model's own white balance comes along (ini key `GlobalColour`). The model shifts the white balance of the whole picture as the scene changes (cooler whenever there is a lot of sky in The Witcher 3; in Forza Horizon 6 the greys of a road went yellow and blue by turns within seconds), so the colours drift as you drive or look around. At 0 it is measured every frame on the greyish parts of the picture, as a gain per colour channel, told apart from the model's change of saturation (which a near-grey colour, a warm-lit wall, shows as a tint of its own), and divided out of every pixel's colour change: greys stay grey, the model's local colour changes stay. A frame with very little grey in it (a loading screen) has less of it taken off. 1 keeps it, as before v0.3.0 |
| **Highlight colour (EV)** | 0 to 4, default 2 | How far above the white point the model's colour change still goes in at full strength. Above it a pixel gets only as much colour as a display that tops out there would show, so a light hundreds of times as bright as the white point does not take on the colour of the model's glow around it (Forza Horizon 6's tail lights went purple). 0 stops at the white point; lower it if bright lights take on odd colours |

### Compare

| Control | What it does |
|---|---|
| **Split screen (original left, NR right)** + **Divider** | Side-by-side at the divider. Pair it with Freeze frame |
| **Preview window** | Off, Model input (what the model sees), Model output (what it returns). Comes with a histogram and a few readings |
| **Zebra stripes** | On the Model input preview: purple where highlights enter the shoulder, red where they are squeezed more than 3 EV. Purple belongs on skies, lamps and reflections, not on walls and faces. Healthy scenes showed roughly 3 to 16% purple |
| **Calibration card** | Draws a test chart onto a frozen frame, with grey steps, mid grey, white, a bright dot and colour patches, all in units of the white point. Put the split-screen divider through the middle: the two halves should look the same. Where they differ, that knob has gone too far |
| **Card corner** | Where the card goes |
| **Diagnostics** | Frames processed, failures, how many times the model was built, the model DLL's version and the requested/active preset, the size the model gets, and the GPU time: the whole NR pass, the model's part and NR's own processing. Not in it: the CPU time in the hooks and the menu's own drawing |

### Depth and sky (experimental)

Folded at the end of the **Model** page. Two experiments with something the game hands DLSS anyway: how far away every
pixel is. Neither does anything until you touch it, and Reset all puts both back.

| Control | Range | What it does |
|---|---|---|
| **Dilate by depth** | Off, On | Each motion vector takes the motion of whatever is nearest among itself and its four neighbours, so the edge of a moving thing moves with the thing, not with what is behind it. `nrprobe --tuning` measured it a little better over most of the frame and a little worse right on thin moving things. Judge it in motion: pan the camera past poles, branches and railings against the sky |
| **Sky local tone** | 0 to 1.5, default 1 | Local tone on the sky alone, as a multiple of Local tone. 1 is the same as the rest of the picture, 0.5 half as much, 0 none. Watch cloud contrast and smooth gradients |
| **Sky local structure** | 0 to 1.5, default 1 | The same for Local structure: the fine texture in clouds. Turn it down if the sky looks grainy |
| **Show what counts as sky** | Off, On | Purple stripes over what the sky sliders work on. Not saved |
| **Combine** | Auto (default), Sky mask only, Average, Keep the lower, Keep the higher | 310.9.16.0 and later (DLLs with the `DLSSNR.MaskBlendMode` key). How Sky local structure and Auto mask's Skin structure work together while both are in use: both set a structure strength, and the model gets one. **Auto** picks for you from the sliders: anything turned down and nothing up, keep the lower (each lowered setting is kept exactly); anything up and nothing down, keep the higher; one up and one down, average (no choice keeps both, each gets half). A line under it says what is in use now and why, with the numbers. **Sky mask only** is the old rule: the sky mask turns Auto mask off. Only structure is combined; Sky local tone always applies. Without Auto mask or with both sky sliders at 1 there is nothing to combine. Taken from the DLL's GPU code and confirmed on an RTX 5090 (`nrprobe --mask-tests`) |

The sky is whatever sits at the far end of the game's depth: the sky dome, and anything else the game never gave a
depth. Indoors, unless a window shows the sky, there is none and the sky sliders have nothing to work on; Show what
counts as sky tells you. The model looks at the picture as a whole, so what the sky gets moves the rest of the
picture too, by about a fifth as much.

### Model input size (experimental)

On the **Picture** page. The 310.8 model costs about 7 ms a frame at 4K on an RTX 5090, nearly all of it inside the
model, and its time follows the number of pixels it looks at. This slider trades some of its effect for some of that
time. DLSS is not touched: the game
renders and upscales exactly as before, and only the model's own copy of the frame gets smaller.

| Control | Range | What it does |
|---|---|---|
| **Model input size** | 33.3% to 100%, default 100% | The model looks at a copy of the frame this big on each side. What it changes is carried back to the full frame along the full frame's own edges, so outlines stay sharp; what thins out is the finest of the model's own detail. 100% is the model on the whole frame, as before. The slider has notches at 33.3%, 50%, 66.7% and 80%: it clicks into one and stays there for a little more mouse travel, so they are easy to hit. Between them it moves in 1% steps. A notch holds on to the grab, so the step just past it is reached by coming back from the other side. Applies while you drag; each new size restarts the model's memory of earlier frames, so the picture looks a touch rougher for a frame or two |

The model's time is on the status line at the top; the size the model actually gets, and the whole pass, are under
Diagnostics on the Compare page. Both are measured on the GPU at every frame (the median of the last 16 frames; the
log's 10-second lines carry them too).

`nrprobe` timed the model alone on an RTX 5090 at 4K: 7.1 ms at 100%, 4.4 at 75%, 3.8 at 66.7%, 2.9 at 50%, and 2.4 for
a 1280x720 picture, which is 33.3%. The slider stops at a third because about 1.7 ms of the model's time does not
shrink with the picture: below that, the picture would keep thinning for very little time back. Judge the trade with
A/B and Split screen.

### Settings

| Control | Default | What it does |
|---|---|---|
| **Menu** | End | Opens and closes the menu |
| **A/B toggle** | not bound | A/B without opening the menu |
| **Freeze frame** | not bound | Freezes and opens the menu; press again to unfreeze |
| **Theme** | Kraft paper | Kraft paper or Dark |
| **Menu colour** | Auto | Auto, SDR, HDR. Pick by hand if the menu looks too dark, too bright or washed out on an HDR display |
| **Menu brightness (nits, HDR)** | 200 | How bright the menu's white is in HDR, 80 to 400 |
| **Green badge (seconds)** | 3 | How long the power LED shows. 0 turns it off, for the minimalists |

To bind a key, click its button and press the key. `Esc` cancels, Clear unbinds.

### Suggested tuning session

1. Stand somewhere with both bright and dark areas. Tick Freeze frame.
2. Click A/B or turn on Split screen and see what NR actually changes. Adjust Strength to taste, pull Colour down if
   colours drift, try each Style.
3. That is usually it. For extra credit, open Advanced, set Preview window to Model input and check the stand-in looks
   like your screen: too bright, push White point (EV) up; too dark, push it down.
4. Unfreeze and walk around. Look at lamps, bright windows and skies for halos, noise or fringes. Found some? Lower Max
   gain, then Strength.

## dlssnr.ini

Optional, lives next to the game's `.exe` (the folder you put `dxgi.dll` in), one `Key = value` per line. The menu
writes it for you; this is for people who like to open the back panel.

| Key | Values | Default | In the menu |
|---|---|---|---|
| `Enabled` | 1 / 0 | 1 | NR on |
| `DetailStrength` | 0 to 2 | 1 | Strength |
| `ColourStrength` | 0 to 2 | 1 | Colour |
| `GlobalColour` | 0 to 1 | 0 | Model white balance |
| `Style` | 0 standard, 1 natural, 2 cinematic | not set (standard) | Style |
| `Intensity` | 0 to 1; more acts as 1 | not set (1) | Model intensity |
| `LocalStructure` | 0 to 2 | not set (1) | Local structure |
| `LocalTone` | 0 to 2 | not set (1) | Local tone |
| `SkinStructure` | 0 to 2, -1 follows local structure; only with `AutoMask = 1` | not set (-1) | Skin structure |
| `AutoMask` | 1 / 0 | not set (0) | Auto mask |
| `Preset` | 0 DLL default, 1 HT, 2 CC Small FP8 | not set (0) | Model weights. 310.8 always selects HT. On 310.9.16.0, 0 and 2 share the same cached feature |
| `MaskBlendMode` | `auto`, 0 to 3 | not set (Auto) | Combine (Model page, Depth and sky): not set or `auto` picks from the sliders; 0 sky mask only, 1 average, 2 keep the lower, 3 keep the higher. Not sent to DLLs without the key (310.8) |
| `InputType` | `auto` / `linear` / `tonemapped` | `auto` | file only; `auto` follows the game's own HDR flag |
| `WhiteSource` | `auto` / `exposure` / `scene` / `manual` | `auto` | White point from |
| `WhiteEV` | -4 to +4 | 0 | White point (EV) |
| `Shoulder` | 0.5 to 0.95 | 0.70 | Highlight shoulder |
| `MaxGainEV` | 0 to 2 | 1 | Max gain (EV) |
| `HighlightColour` | 0 to 6 | 2 | Highlight colour (EV) |
| `Compare` | 1 / 0 | 0 | Split screen |
| `CompareSplit` | 10 to 90 | 50 | Divider |
| `Preview` | `off` / `input` / `output` | `off` | Preview window |
| `Zebra` | 1 / 0 | 1 | Zebra stripes |
| `CardCorner` | `topleft` / `topright` / `bottomleft` / `bottomright` | `bottomleft` | Card corner |
| `MenuKey` | virtual-key code, hex | `0x23` (End) | Menu |
| `ToggleKey` | same, 0 = not bound | 0 | A/B toggle |
| `FreezeKey` | same | 0 | Freeze frame |
| `MenuTheme` | `paper` / `dark` | `paper` | Theme |
| `MenuColour` | `auto` / `sdr` / `hdr` | `auto` | Menu colour |
| `MenuNits` | 80 to 400 | 200 | Menu brightness |
| `Badge` | 0 to 10 seconds | 3 | Green badge |
| `DilateMotion` | 1 / 0 | 0 | Dilate by depth |
| `SkyTone` | 0 to 2 | 1 | Sky local tone |
| `SkyStructure` | 0 to 2 | 1 | Sky local structure |
| `ShowSky` | 1 / 0 | 0 | Show what counts as sky; the menu never saves it |
| `ModelScale` | 33.3 to 100, read as the nearest of the slider's steps | 100 | Model input size |
| `StatsLog` | seconds, 0 = off | 10 | file only; a statistics line in the log every N seconds (`tools/bzstats.py` reads them); on by default while Banana-Zero is being developed |
| `DumpEvery` | seconds, 0 = off | 0 | file only; a frame dump to `%LOCALAPPDATA%\Banana-Zero\dumps` every N seconds, at most 16 (`tools/bzdump.py` turns them into pictures) |

The file accepts wider ranges than the menu's sliders. Freeze, the calibration card, the sky's stripes and A/B are
never saved.

When the menu cannot write the file next to the game (a read-only folder, the file held open by another program, or a
security tool that stops the game replacing files), it writes its own copy, the file it read plus your changes, to
`%LOCALAPPDATA%\Banana-Zero\<the game's exe name>\dlssnr.ini`, for example `...\Banana-Zero\GTA5_Enhanced\dlssnr.ini`.
At the next start the newer of the two is read: whichever was changed last, in the menu or by hand, counts. While the
game runs, only the file that was read is followed: once the copy is the one read, edit the copy by hand, not the
file next to the game (that one is not picked up then, and the menu's next save makes the copy the newer again).
`dlssnr.log` names the file it read and the one it wrote. Delete the copy to go back to the file next to the game.

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| No green square | DLSS is off in the game, the files are in the wrong folder, or `nvngx_dlssnr.dll` is missing. Read `dlssnr.log` next to `dxgi.dll`; it says what happened and why |
| `End` does nothing | The game is not running DLSS at that moment (main menu, loading screen), or another tool uses End. Rebind `MenuKey` |
| The game crashes at start | Another `dxgi.dll` or overlay is fighting for the same spot. Try with only Banana-Zero |
| Resident Evil Requiem closes a few seconds in, NR on or off | The game's tamper check. Install [REFramework](#re-engine-games-and-reframework) |
| Halos, noise, white fringes | Lower Max gain (EV), then Strength |
| Colours look off | Lower Colour |
| Menu too dark or washed out in HDR | Set Menu colour by hand and adjust Menu brightness |
| Menu changes do not reach `dlssnr.ini` next to the game, or are gone after a restart | Read `dlssnr.log`. `could not write ... (error 5 at the replace)` means the file is read-only, or Windows or a security tool refused the game the file; `(error 5 at the write)` means the game may not write that folder; `(error 32 at the replace)` means another program holds the file open (in GTA V something does while the game runs). In each case the menu saves its own copy instead, and the next start reads it (see [dlssnr.ini](#dlssnrini)). To keep the file next to the game after error 5 from a security tool, allow the game's `.exe` in that tool. `could not write ... either` means the copy failed too, and the changes are lost |
| Something failed | Any failure means "no NR on this frame" and the game carries on as normal. `dlssnr.log` and `dlssnr.prev.log` (the previous session) have the details. Attach them to an issue |

## Known limitations

- **DirectX 12 only.** Vulkan is the next milestone. DX11 is not planned.
- **Tested in exactly five games.** The `dxgi.dll` export list comes from Windows 11; other Windows versions are
  untested.
- **It costs frame time.** About 7 ms per frame for the whole NR pass on an RTX 5090 at 4K output, nearly all of it
  inside the model. The status line shows what it costs on your machine, and Model input size trades some of the
  effect for time.
- **The model's knobs are undocumented.** `nrprobe --tuning` measured that they act and what their defaults are; what
  each one does to the picture is our best guess from its name.
- Night scenes in Witcher 3, the pause menus and photo modes have not been tested specifically.
- The menu keeps the mouse from the game, and in most games the keyboard, but not a gamepad. In Gears of War E-Day
  the keys pressed with the menu open reach the game too. A key held as the menu opens and still held ten seconds later
  can stay held for a game that reads raw input (see [The in-game menu](#the-in-game-menu)).

## Version history

| Version | What changed |
|---|---|
| v0.3.5 | Switching between HT and CC Small FP8 on 310.9.16.0 reuses the two features at the current output size. Freeze stays on the selected DLSS handle. Shutdown finishes pending menu saves in order. Zero Strength skips idle model work, and zero Colour skips the separate white balance passes. Defaults and shaders are unchanged. Tested with the real model on an RTX 5090 outside games. |
| v0.3.4 | A menu change made while a DLSS evaluation waits for the menu lock keeps its pending save and temporary A/B state. The settings concurrency test starts from a valid snapshot, so an early reader no longer reports a false failure. Preview and readout deadlines keep their 30 Hz / 10 Hz cadence across different frame rates, instead of shortening every interval. White-balance sums use a precision chosen for the model's actual size, retaining the 4K precision and avoiding signed integer overflow at 8K; when the grey weight is below its rounding uncertainty, the correction uses the mean tint without fitting a slope. Defaults are unchanged. Built and checked on GitHub's Windows runner; this release has not been tested on an RTX GPU, with the real NR model, or in a game. |
| v0.3.3 | Less work around the model, a simpler menu, the same picture. A frame with statistics (StatsLog, or the preview) no longer sums the white balance twice; the white balance's sums now come out the same every run (with Model white balance on, the same frame could differ by the smallest step from run to run). The NR pass binds its own state once a run of passes, writes a descriptor only when its view changed (4 a frame instead of 20) and, with NR off, leaves the game's command list alone. The menu draws its picture over the game's only where the panel is, renders the preview at 30 Hz and its readouts at 10 Hz, and a mouse that only moves no longer contends with the frame. Settings are copied whole instead of kept as snapshots freed five seconds later (a table that, full, kept the rest for ever). The menu has four pages: **Picture**, **Model** (Depth and sky folded at its end), **Compare** (with Diagnostics) and **Settings**; sliders show their value; the head says what NR's own processing costs on the GPU beside the model. Measured at 4K on an RTX 5090: 0.005 ms less on the GPU, most of the gain is on the CPU. The picture is the same as v0.3.2's, to the smallest step in a tenth of a percent of pixels with Model white balance on |
| v0.3.2 | **Model white balance** no longer goes wrong on a frame mostly of one saturated colour. v0.3.1 summed the greyish pixels' colours and their squares rounded at every wave of threads, and took the spread as the difference of two large sums; in a frame with little grey, all of one strong colour, that difference was mostly rounding, and the fit could take several EV of colour off the frame (the test of it took (-0.8, +1.6) EV off where (+0.07, -0.14) was right). The spread is now summed around the mean in a pass of its own, each group of threads rounds once, the rounding the sums can still hold counts against the fit, and a fit that has to reach far from the greyish pixels to find grey counts for less: a frame of one colour gets its mean tint taken off, as v0.3.0 did. Where the greyish pixels lie near grey the picture is as v0.3.1's: on the Quake II RTX frames it was measured on, the colour left on near-grey pixels is within 0.003 EV of it. Frames whose greyish pixels are all strongly coloured now get nearer their mean tint taken off, as with v0.3.0. The log's statistics line also gives how far the fit reaches (d^2). The pass costs 0.05 ms more at 4K |
| v0.3.1 | **Model white balance** tells the model's white balance apart from its change of saturation. The model also takes some colour out of near-grey colours (a warm-lit wall loses a little of its warmth), and v0.3.0 took the mean tint of all greyish pixels for the white balance, so in a warm or colourful scene it divided out the wrong amount and the greys' colour moved from frame to frame more than with no correction at all. The white balance is now the tint of a grey, fitted every frame over the greyish pixels against their own colour; where they all have one colour it is their mean tint, as before. Measured on path-traced Quake II RTX frames through the real DLSS, `dxgi.dll` and model, each frame shown on its own after a Reset, with no motion and a fixed white point, the model's picture taken once it had settled: the colour left on near-grey pixels is about 30% less, and its change from one such frame to the next 30 to 40% less. That says nothing yet of play, where the model's history, motion vectors and the scene meter come in. Saturated colours keep about 0.01 to 0.02 EV less of their warmth or coolness. A frame mostly of one saturated colour could get a wrong colour correction of several EV; fixed in v0.3.2. The log's statistics line gives the fitted white balance and the greys' mean tint side by side, and calls the grey after the composite what it is, a prediction. New: `nrhost.exe` and `tools\nrloop.py`, which run the whole pass on real DLSS without a game, and `tools\q2capture.py` for frames to run it on. The default picture differs from v0.3.0 where the model shifts the white balance |
| v0.3.0 | The colours no longer drift and bright lights no longer turn purple; the picture no longer breathes. The model shifts the white balance of the whole picture as the scene changes (in Forza Horizon 6 the greys of a road went yellow and blue by turns within seconds). **Model white balance** (Advanced, default 0) measures that shift every frame on the greyish parts of the picture, as a gain per colour channel, and divides it out of every pixel's colour change: greys stay grey, the model's local colour changes stay, and a frame with little grey in it has less taken off. The model's colour change now goes in at a pixel's own light only up to **Highlight colour** (new, default 2 EV) above the white point, so a light hundreds of times as bright as the white point no longer takes on the colour of the model's glow around it. The scene meter follows a brighter scene within about a second and a darker one over several, and lets the brightness wander by a quarter of an EV without following it; in Forza Horizon 6, which gives no exposure, it had moved the white point by up to 3 EV within two seconds. **Global brightness** and **Highlight restore** are gone: the first took off a mean that the highlights outweighed, the second had been off since the first playtest. Files that still have them load as before, without a word in the log. The statistics line in the log says how much of the model's white balance was found and taken off. The default picture differs from v0.2.1 |
| v0.2.1 | Four fixes found by reading the code against Direct3D 12's rules; none has been seen to go wrong in a game. When the game changes its render resolution without changing its output size (another DLSS quality mode, or dynamic resolution), a typeless depth or motion vector texture was still copied for the model at its old size; its copy now follows the texture. A depth texture is now copied whole, as Direct3D 12 requires, both for the model and for the frozen frame. After the NR pass the game's graphics descriptor tables are set again too: the pass changes the descriptor heaps, which leaves them undefined, and a game that draws on after DLSS without setting them again could read the wrong descriptors. Textures and model features that are no longer used are released only once the GPU has finished every frame that used them, and a frame's descriptors are written again only once the GPU is done with the frame that last used them, rather than after a count of 8 frames (a frame that would have to wait goes without NR instead). The picture is the same as v0.2.0 |
| v0.2.0 | A little less GPU time for the NR pass. The scene meter runs only on the frames that use it: with the game's exposure (Auto in TLOU2 and GTA V, or Game exposure) or Manual as the white point, its pass over the whole frame is no longer run. Where it does run (Scene meter, or Auto in a game that gives no exposure, such as Witcher 3) it reads one pixel in sixteen, a different one in each 4x4 square so that no pattern in the frame falls in step with them; on the 160x90 test frame the white point it finds is within 0.04 EV of the one from every pixel, and a real frame has hundreds of times more pixels. A switch to the meter (GTA V around its pause menu, with Auto) starts from that frame's own brightness, not from a value followed over the frames before. With the game's exposure or Manual the picture is the same as v0.1.8 |
| v0.1.8 | With Model input size below 100%, the three textures that carry the model's change back to the full frame are made at the model's size, not the frame's: at 4K about 150 MB less video memory at 50%, about 175 MB at 33.3%. The menu's own shaders are compiled with the build, so the first open no longer compiles them in the game. A first open whose swap chain check took more than 5 seconds could leave that check writing to memory no longer its own; it no longer can. `dlssnr.ini` saved again with the same values (only a comment changed, say) is no longer taken as a new file, so the menu keeps its unsaved changes. The picture is the same as v0.1.7 |
| v0.1.7 | Model file 310.9.16.0 works, as well as 310.8. It carries a second set of weights, CC Small FP8, and uses it unless told otherwise: the new **Model** page picks DLL default, HT (the weights 310.8 has) or CC Small FP8, and `Preset = 1` brings back HT. A change of weights rebuilds the model, and only when the weights really change. The new model can use the sky sliders and Auto mask together: on the Depth page, **Sky + Auto mask** has Auto mask, Skin structure and **Combine**, which on Auto picks how the two masks work together from the sliders and says what it picked and why. A later model file is recognised by what it carries, not only by its version number. Slider values are saved exactly (1.0625 used to come back as 1.062). 310.9.16.0 has been tested on an RTX 5090 outside games (both weight sets, every mask combination, Model input size down to 33.3%), not yet in games. With model 310.8 the picture is the same as v0.1.6 |
| v0.1.6 | Grand Theft Auto V Enhanced works. The mouse works in the game after the menu closes: the menu's mouse no longer goes through Dear ImGui's Win32 backend, which took and released the mouse capture on GTA V's window at a click in the menu (v0.1.3 did at every click; v0.1.5 still could before the first raw mouse data). A key or mouse button held as the menu opens keeps its device the game's until it is let go, ten seconds at most. NR no longer skips a frame at each command list's first pass: GTA V records DLSS on many different command lists, so v0.1.5 skipped 1,001 of 19,707 frames there, most of them in the first minute and then one every few seconds, seen as walls and pale surfaces flashing brighter; v0.1.6 skipped 2 of 33,960, both before NR had run once. When the menu cannot replace `dlssnr.ini` next to the game (in GTA V something holds it open while the game runs), it saves a copy in `%LOCALAPPDATA%\Banana-Zero`, and the newer of the two is read at the next start. The log says much more while Banana-Zero is being developed: why NR skipped a frame and why Banana-Zero restarted the model's memory (the first 20 times for each reason, then the 32nd, 64th and so on), a line every 10 seconds that counts them all, and `StatsLog` on by default. The picture is the same as v0.1.5 wherever NR ran before |
| v0.1.5 | NR runs on every frame in games whose command lists each carry a function table of their own: in Gears of War E-Day v0.1.4 ran it on about 2.5% of the frames, v0.1.5 on 99.8%. The menu reads the mouse (and, where it has to, the keyboard) from raw input on a thread of its own, so it works in games whose window messages no hook sees, and while it is open Windows makes no mouse messages for the game, so a click in the menu is not also a click in the game. The picture is the same as v0.1.4 wherever NR ran before |
| v0.1.4 | Resident Evil Requiem works, with [REFramework](#re-engine-games-and-reframework). The NR pass now puts back what the game had bound on its command list (some games, RE Engine among them, rely on it surviving the DLSS call, and crashed), and the menu opens, works and closes alongside REFramework's own hooks. `dlssnr.ini` is read next to the game's `.exe` first. The menu reads its input without touching the game's window procedure. The picture is the same as v0.1.3 |
| v0.1.3 | The release candidate held up in play and is now the current release: [Speed (experimental)](#model-input-size-experimental) and [Depth (experimental)](#depth-and-sky-experimental) are in. New since the candidate: Model input size goes down to 33.3%, with notches at 33.3%, 50%, 66.7% and 80% and 1% steps between them. Leave both pages as they come and the picture is the same as v0.1.2 |
| v0.1.3-rc.1 | A release candidate, published as a pre-release: v0.1.2 stays the current release until this one has seen more games. New: [Speed (experimental)](#model-input-size-experimental), the model on a smaller copy of the frame for less GPU time, with the pass's GPU time on the page; [Depth (experimental)](#depth-and-sky-experimental), motion vectors dilated by depth and the sky's own Local tone and Local structure. New for builders: `nrprobe --subrects`. Leave both pages as they come and the picture is the same as v0.1.2 |
| v0.1.2 | The knobs are connected now. Style and the five Model knobs were handed to the model only when it was created, but the model reads them every frame, so in v0.1.1 they did nothing. They now act from the next frame, every slider applies while you drag, and turning a knob no longer rebuilds the model. New: `nrprobe --tuning` measures what the knobs do |
| v0.1.1 | The first public release. The menu and this manual learned English |

## How it works

- `dxgi.dll` forwards every export of the real `System32\dxgi.dll` (generated stubs, see `tools/gen_dxgi_exports.py`),
  so the game gets its DXGI as usual.
- When the game loads the driver's NGX runtime (`_nvngx.dll`), Banana-Zero patches five of its exports: Create,
  Evaluate, Release, Shutdown and Shutdown1. The game's own DLSS calls go through unchanged, byte for byte, return
  values included.
- After a successful SR or RR evaluate, on the same command list, the NR pass encodes the stand-in picture, runs the
  model 1:1 at display size (no upscaling, it does not replace DLSS), and composites the result back.
- The composite takes only the model's *ratio* of change per pixel and applies it to the untouched HDR frame, capped
  by Max gain. That is why the model cannot make the whole picture blow out or go dark. Its colour change goes in at
  most at the brightness Highlight colour sets above the white point, so a light far brighter than that gets no more
  colour than one at it.
- With Model input size below 100% the model gets a smaller copy instead, each of its pixels the average of the frame
  pixels it covers. Its change comes back to full size through a guided filter: fitted in small windows against the
  brightness of the model's input, applied to the brightness of each full-size pixel, and never more than the model
  itself changed at the four nearest of its pixels. The model is not rebuilt for this; each frame it is simply handed
  a smaller part of its input and output.
- The model only uses what the game already gives DLSS: colour, depth and motion vectors. No per-game patching.
- The NR pass binds descriptor heaps, a compute root signature and pipelines of its own on the game's command list.
  Banana-Zero follows what the game has bound (through the command list's function table, or each list's own where
  every list carries one) and binds it again when the pass is done, because some games set it once and expect it to
  survive the DLSS call. That includes the game's graphics descriptor tables, which a change of descriptor heaps
  leaves undefined.
- Every recording into the game's command list ends with a small marker the GPU writes once it has finished the work
  before it. Banana-Zero reuses its descriptors and releases textures it no longer needs only once those markers show
  the GPU is done with them; it never waits for the GPU. It follows lists from the first DLSS frame it sees, before NR's own first frame, and knows
  each one from its creation (for that it also takes the device's CreateCommandList entry) or its last Reset after
  that; a list it saw neither of (one already recording at that first frame) gets no NR on that one frame.
- **Why the bridge DLL?** The model only accepts callers whose file name contains `nvngx.dll`, and the driver's NGX
  runtime refuses to load the model itself because of its signature. So `dxgi.dll` calls it through
  `banana.nvngx.dll`, which knows no parameter names and just passes calls along.
- Teardown order matters: the model shuts down first, then the NGX runtime.
- Banana-Zero does not touch ray tracing, path tracing, sharpening, frame generation or Reflex.

## Building

You need Visual Studio 2022 (Build Tools are enough, toolset v143), Windows SDK 10.0.26100.0 (its `dxc.exe` compiles
the shaders), and `git` and `python` on your `PATH`.

```
"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe" dlssnr.sln -p:Configuration=Release -p:Platform=x64 -v:minimal -m
```

The output lands in `build\Release\`: `dxgi.dll`, `banana.nvngx.dll`, and the test programs. Both DLLs carry a build
stamp from `git describe --always --dirty --abbrev=7` and refuse to work with a partner from a different build.

`dlssnr.log` lives next to `dxgi.dll`. Each line starts with seconds since the log opened; it records the build stamp,
which real `dxgi.dll` was loaded, when the NGX runtime was hooked, each Create and Release, the NR setup, menu events
and a periodic report.

### Tests

Run these from the repository root after a build. Exit code 0 means pass; a nonzero code means failure.
`menutest --no-input` skips the two device-input suites, for testing settings and the panel without sending keyboard or mouse events.

| Program | Needs | Checks |
|---|---|---|
| `build\Release\dxgitest.exe` | nothing special | The export table matches the real `dxgi.dll`, every export reaches its real function, and a DXGI factory and D3D12 device can be made through ours |
| `build\Release\ngxtest.exe` | nothing special | The five hooks against a fake NGX runtime and the bridge against a fake model |
| `build\Release\menutest.exe` | nothing special | Draws the panel with no GPU, drags sliders with fake mouse events, checks that every step of a drag applies at once, right-click reset and the ini write-back. Then the menu's input on a hidden window with a message loop of its own: the hook, the raw input going to a thread of ours with the mouse's window messages off, and the game's own registration put back. Then a game that registers its raw input as GTA V does (no window, no flags), its window holding the mouse capture: a click in the menu leaves the capture alone and asks the game's window for no `WM_MOUSELEAVE`, a key held at the open keeps the keyboard the game's until it is let go, and a wheel notch in every frame is taken in that frame, every frame ending at the menu's own pointer. Then the menu's own copy when a file cannot be replaced (a read-only one), with `%LOCALAPPDATA%` pointed at the test's own folder under `%TEMP%`. It sends F24 and a one-count mouse move and back with `SendInput`, which leave your keyboard and cursor as they were |
| `build\Release\shadertest.exe` | any D3D12 GPU | Runs the shaders on synthetic frames and compares them with the same maths on the CPU, and checks that the game's compute state is followed and put back after the NR pass, also on lists with function tables of their own, that the game's graphics descriptor tables are set again after the descriptor heaps, and that a list made or reset after Banana-Zero began following lists is known at its first pass. Also that a typeless depth texture copied whole into a typed one holds every texel where it lay, and that the completion marker lands once the list has run |
| `build\Release\modeltest.exe [old-dll new-dll]` | no GPU | Checks typed parameters, sticky-default resets, profiles and rebuild decisions. Optional fixtures are inspected as file version resources, not executed |
| `build\Release\nrprobe.exe [--model <path>] [--preset N] [--mask-blend N]` | RTX 50 + `nvngx_dlssnr.dll` | Creates and evaluates the real model on the real GPU, then tears down in the same order as `dxgi.dll`. Every auxiliary feature uses the selected preset too |
| `build\Release\nrprobe.exe --model <path> --preset N --mask-tests` | the same; a DLL with MaskBlendMode | Runs all 16 combinations of blend mode, AutoMask and external mask (finite output each), then checks the modes' behaviour: 1 to 3 equal 0 without Auto mask or without an external mask, differ from 0 with both, and min differs from max |
| `build\Release\nrprobe.exe --model <path> --preset N --preset-tests` | the same; a DLL with two weight sets | Creates a feature per preset request 0, 1 and 2 and checks that requests selecting the same weights give the same picture and the others do not, so the creation key demonstrably reaches the model |
| `build\Release\nrprobe.exe --tuning` | the same | Also measures what the model does with its knobs: that each one acts when written every frame, the model's own defaults and clamps, which motion-vector scale it wants, whether motion vectors dilated by depth help it along moving edges and thin bars, whether a control mask sets it per pixel, and, given Witcher 3 frame dumps (`DumpEvery`), how each setting moves the colours |
| `python tools\nrloop.py identity` (also `bright`, `night`, `frames`) | RTX 50, the model and a DLSS DLL (`python tools\nrloop.py prepare --model <path> --dlss <path>` copies them into `build\Release`), Python with numpy | Runs `build\Release\nrhost.exe`, a game with no window: DLSS Super Resolution at DLAA through the driver's NGX runtime, `dxgi.dll`'s NR pass after it with the real model, and a second DLSS feature on the same input that NR does not follow, so every frame comes out with NR and without. `identity`: NR off and DetailStrength 0 leave DLSS's picture bit for bit. The others measure from the pictures themselves what NR does to greys and colours, on synthetic scenes or on frames from `tools\q2capture.py` (Quake II RTX's demo, path traced, in HDR; it needs the display in Windows' HDR mode). One run at a time: each writes `dlssnr.ini` beside `nrhost.exe` |
| `build\Release\nrprobe.exe --subrects` | the same | Runs the model on smaller pictures inside a feature made for the full one, as Model input size does: that the result matches a feature made at the smaller size, that nothing outside the smaller picture is written, how long each size takes, and which motion-vector scale it wants then |

### Regenerating the export stubs

`src/dxgi.def`, `src/dxgi_stubs.asm` and `src/dxgi_exports.h` are generated from the real `dxgi.dll`. Do not edit them
by hand:

```
python tools\gen_dxgi_exports.py
```

Every build compares the new `dxgi.dll` with the local `System32\dxgi.dll` and warns when Windows has added exports.

### Releasing

1. On a Windows PC, in a fresh clone, create an annotated tag on `main` whose message is the release notes:
   `git tag -a vX.Y.Z -F notes.txt`. Git drops every line that starts with `#` from a tag message, so no Markdown
   headings. A release candidate is tagged `vX.Y.Z-rc.N` and goes through the same steps; it is published as a
   pre-release, and the latest release stays the one before it.
2. Check out the tag, build, and run every test above.
3. `python tools\package_release.py vX.Y.Z` checks the tree is exactly at the tag and both DLLs are stamped with it,
   then writes `dist\vX.Y.Z\Banana-Zero-vX.Y.Z.zip` and `SHA256SUMS.txt`.
4. Branch `release/vX.Y.Z` from the tag, commit only `dist\vX.Y.Z\`, push the tag, then push the branch.
5. `.github/workflows/release.yml` verifies the package again and publishes the release. It builds nothing: what ships
   is exactly what was built and tested on the PC.

### Source map

| Path | What |
|---|---|
| `src/main.cpp` | `DllMain`: loads the real `dxgi.dll`, fills the forwarding table |
| `src/ngx_hook.*` | The five NGX hooks |
| `src/nr_dx12.*`, `src/nr_frame.h` | The NR pass: bridge, model, parameters, build and rebuild, encode, model, composite |
| `src/model_config.*` | Known DLL version profiles, typed creation/evaluation keys, preset rebuild decisions |
| `src/nr.hlsl`, `src/nr_stats.hlsl`, `src/nr_common.hlsli`, `src/nr_shared.h` | The compute shaders and the maths they share |
| `src/settings*` | `dlssnr.ini`: reading, hot reload, the menu's write-back and its own copy |
| `src/menu*`, `src/overlay_dx12.*`, `src/keys.*`, `src/freeze.*` | The menu, drawn with Dear ImGui on the game's swap chain |
| `src/dxgi.def`, `src/dxgi_stubs.asm`, `src/dxgi_exports.h` | Generated export forwarding |
| `bridge/` | `banana.nvngx.dll` |
| `tests/` | The test programs above, plus a fake NGX runtime and a fake model |
| `tools/` | Build helpers, packaging, `bzstats.py` / `bzdump.py` for the measurement output, and `nrloop.py` / `q2capture.py` for the closed loop |
| `third_party/imgui/` | Dear ImGui v1.92.9b, unmodified |
| `sdk/` | NVIDIA NGX SDK headers |

## Help wanted

Banana-Zero was built by one enthusiast and a lot of patience. Things we would love help with:

- **More games.** Try any DX12 game with DLSS on an RTX 50 card and open an issue with the game, your folder and both
  log files, whether it worked or not.
- **Vulkan support.** The obvious next step. The NGX calls look the same; the plumbing does not.
- **Tuning.** Since v0.1.2 the model's knobs actually do something. What, exactly? Style, Local structure, Local tone
  and friends are undocumented, so screenshots with A/B pairs are gold.
- **HDR know-how.** The white point and shoulder defaults come from two playtests in two games. `StatsLog` and
  `DumpEvery` plus the two Python tools give you the numbers to argue with.
- **Frame time.** A proper measurement of this build, and ideas to make the non-model part cheaper without touching
  image quality.
- **Gamepad users.** The menu does not block the gamepad yet.

Pull requests are welcome. Please run the tests before sending one, and say what you tested on.

## Code signing

Who may sign Banana-Zero's releases, how they are built and what is signed: [Code signing policy](docs/CODE_SIGNING_POLICY.md).

## License and fine print

Banana-Zero's code is MIT licensed, see [`LICENSE`](LICENSE). `dxgi.dll` includes Dear ImGui (MIT); see
[`THIRD_PARTY_NOTICES.txt`](THIRD_PARTY_NOTICES.txt).

Banana-Zero is an unofficial hobby project. It is not affiliated with, endorsed by or supported by NVIDIA. NVIDIA,
GeForce, RTX and DLSS are trademarks of NVIDIA Corporation. `nvngx_dlssnr.dll` belongs to NVIDIA and is not
distributed here. Using injected DLLs in games with online components or anti-cheat is at your own risk.

No bananas were harmed in the making of this software.
