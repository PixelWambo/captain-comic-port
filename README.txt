The Adventures of Captain Comic - native Windows port
====================================================
Version 1.2 - Port by PixelWambo, made with Claude

This is a reimplementation of the Captain Comic game engine (Revision 5, 1991,
Michael A. Denio) in C. It runs directly on Windows 10/11 (64-bit), without
DOSBox and without an emulator.

The engine itself contains no game data. Graphics, levels, sounds and music
are read from your original game files at startup.


INSTALLATION
------------
1. Copy CaptainComic.exe into the folder with the original game files
   (COMIC.EXE, *.TT2, *.PT, *.SHP, SYS000.EGA ... SYS005.EGA).
2. Double-click CaptainComic.exe.

Windows SmartScreen may warn on the first start because the file is not
signed: "More info" -> "Run anyway".

You can also pass the data folder as a parameter:
   CaptainComic.exe "C:\Games\Comic"

Checking smoothness: start with  CaptainComic.exe -fps  and the window title
shows the frame rate, the longest frame of the last second, the display's
refresh rate and how the game syncs to it (vblank, DWM or timer).


CONTROLS (original keys + extra keys)
-------------------------------------
  Left / Right arrow       walk
  Space                    jump (hold longer = higher)
  Ins  or  Ctrl            fireball (Blastola Cola)
  Alt  or  Up arrow        open door (key needed)
  Caps Lock or Down arrow  teleport (Teleport Wand needed)
  Esc                      menu (pause)
  P                        pause without menu: the picture stays visible,
                           "PAUSED" is shown at the top; P (or Esc) resumes
  F1 / F2                  sound on / off
  F11 or Alt+Enter         fullscreen on/off

The keys for walking, jumping, fire, door and teleport can be changed in the
menu under "Controls". A KEYS.DEF from the DOS version is taken over on the
first start.


GAMEPAD
-------
Xbox-compatible controllers (XInput) are detected automatically, even when
they are plugged in during the game.

  D-pad / left stick       walk, up = door, down = teleport
  X or B                   jump
  A or right trigger       fireball
  Y                        teleport
  Start or Back            menu

The buttons can be changed in the menu under "Controls" (Device: Gamepad).
The left stick always works like the D-pad.

In menus: D-pad to select, A to confirm, B to go back. On title and info
screens, A continues.

PlayStation or Switch controllers work through Steam or DS4Windows, which
present them as Xbox controllers.


MENU (Esc)
----------
On the very first start the program asks for the menu language (English,
German, Italian, Spanish, Portuguese, Russian, Polish) and the game mode:
"Modern mode" (smooth scrolling, new jump physics and more) or "Classic mode"
(the classic experience, everything as in the original). Both can be changed
later in the menu.

The menu opens during the game and already on the title, story and help
screens (Esc, or Start on the gamepad). From there you can, for example, load
a saved game directly or jump straight into a new game with "Restart".

  Up/Down arrow      select an entry
  Left/Right arrow   change a value (volume, save slot 1-5)
  Enter              execute
  Esc                resume (or go back from a submenu)
  Q                  quit the program

  Volume          0 (off) to 10, default 5 (50 %); the steps follow the ear
  Fullscreen      on/off (also F11 or Alt+Enter)
  CRT filter      CRT monitor look: scanlines, slight blur, RGB mask,
                  darkened edges
  Menu language   Enter opens the list of all languages, Left/Right
                  switches directly
  Modern features submenu:
    Modern sound    on/off (see below), default: on
    Smooth scroll   on/off (see below), default: on
    Parallax        on/off (see below), default: on
    Modern jump     on/off (see below), default: on
  Cheats          infinite lives, i-frames, invincibility (see below)
  Save            saves the complete game state in slot 1-5
  Load            loads a saved game (also into another level)
  Controls        change the keys or gamepad buttons (switch "Device" at
                  the top): select an action, press Enter, then press the new
                  key or button (Esc cancels). If the key is already in use,
                  the two are swapped. "Defaults" restores the original
                  layout. F1-F4 and Esc are reserved.
  Restart         starts a new game immediately, without the title screens
                  (asks twice)
  Title screen    ends the current game (asks first)
  Info            Captain Comic 1988 by Michael Denio, port by PixelWambo,
                  made with Claude, version number
  Quit            closes the program (asks first)

Saved games (comic_slot1.sav ...) and settings (comicport.cfg) are stored in
the game folder. If that folder is not writable (e.g. under C:\Program Files),
they go to %APPDATA%\CaptainComic.


MODERN JUMP
-----------
In the original, Comic can hardly be steered in the air: he keeps drifting in
the old direction, and turning around on the ground costs a step. With
"Modern jump" (default: on):
- direct air control: Comic moves as long as you hold a direction and stops
  or turns around immediately
- turning around on the ground without delay
- jump buffer: a jump pressed shortly before landing is done on landing
- coyote time: you can still jump shortly after leaving an edge
- faster response: a jump on the ground triggers the next game step at once
  (on average 25 instead of 62 ms delay)
- round jump arc: with smooth scrolling the vertical movement is averaged over
  the game steps instead of showing corners in the arc (adds about 55 ms
  delay, only to the vertical movement)
Jump height, gravity and everything else stay as in the original.
For the original feel, switch it off in the menu.


MODERN SOUND
------------
The sound effects and the title music are stored in the game as note
sequences. The original plays them as harsh square waves on the PC speaker.
"Modern sound" plays exactly the same notes with the same lengths, but softer
and fuller:
- gentle attack and release instead of clicks
- effects glide between notes and have a deeper undertone
- the music gets a rounder tone with a light vibrato
- stereo reverb
Switched off, it sounds like the original PC speaker.


PARALLAX
--------
In the outdoor levels and behind some windows there are extra background
layers that scroll slower than the game world and so create depth:
- Lake: the mountains with the tree line, islands and shore (half speed),
  behind them the clouds (even slower)
- Forest: the original stars
- Space: two layers - planets, big stars and the galaxy (slower), and at the
  very back the small stars (slowest). The moon hills stay in front.
  As many planets are visible as in the original.
- Shed (rooms with a landscape window): two layers behind the window - trees
  and water (70 %), and behind them sky, clouds and mountains (40 %); both
  continue seamlessly (mirrored) to the left and right
- Castle: the stars behind the windows (at the very back)
- Base: behind the windows the small stars (at the very back) as well as
  planets and big stars
For this, objects floating freely in the sky are detected automatically and
moved from the foreground to the background layer. Everything Comic can walk
on, as well as houses, walls, bridges, the sign, the rocket, the base
entrances and all characters stay in the foreground. The other indoor levels
stay as they are.


CHEATS
------
In the menu under "Cheats" (all off by default):
  Infinite lives  No life is ever lost; the game never ends.
  I-frames        After a hit, Comic is invincible for about 2 seconds;
                  enemies pass through him during that time. A red/yellow
                  outline blinks around Comic meanwhile.
  Invincibility   Enemies cannot hurt Comic at all (falling into a pit still
                  costs a life).


SMOOTH SCROLLING
----------------
The original moves the picture and the characters in 8-pixel steps, about
9 times per second. With "Smooth scroll" the steps in between are calculated
for every screen refresh, so the background, Comic and the enemies glide
smoothly. The game logic stays unchanged. In return, the picture shows the
game about 1/10 second late. If you notice it, switch it off in the menu.
Every frame is synchronised to the monitor's refresh (vblank). If it still
stutters, try the window instead of fullscreen, switch off the CRT filter, or
turn off G-Sync/FreeSync for the game.


DIFFERENCES TO THE DOS VERSION
------------------------------
- The text-mode start menu (define keys / calibrate joystick) is missing; the
  game starts directly with the title screen. Joysticks are not supported.
- After the high score list the game returns to the title screen instead of
  to DOS.
- Extra keys (Ctrl, Up/Down arrow, F11, P).
- Esc opens a menu with volume, game modes, cheats and saved games instead of
  the simple pause screen.
- The picture is scaled to a 4:3 aspect ratio, like on a CRT monitor.
- The PC speaker is played through the sound card (original or modern).

In classic mode (all modern features off), game logic, physics, enemy
behaviour, timing (about 9 game steps per second) and graphics output match
the original exactly. This was verified by running the original COMIC.EXE in
an 8086 emulator side by side with the port, with identical input: the game
state and every displayed picture were byte-identical, step by step.


BUILDING FROM SOURCE
--------------------
With MinGW-w64 (on Windows via MSYS2, or on Linux as a cross compiler):

  cd src
  x86_64-w64-mingw32-windres icon.rc -O coff -o icon.res
  x86_64-w64-mingw32-gcc -std=c99 -O2 -s -static -mwindows -o CaptainComic.exe ^
      comic.c synth.c win32_main.c icon.res -lwinmm -lgdi32 -luser32 -lm

Files:
  src/comic.c          game engine (platform independent)
  src/win32_main.c     Windows window, keyboard, gamepad, CRT filter
  src/synth.c          sound generation (original and modern)
  src/platform.h       interface between the two
  src/font8x8_basic.h, font8x8_ext_latin.h
                       8x8 font for the high score list and the menu
                       (public domain, Daniel Hepper / Marcel Sondaar)
  src/font8x8_extra.h  Polish and Cyrillic letters in the same style
  src/lang.h           menu texts in all seven languages
  src/icon.ico, icon.rc  program icon
