# Captain Comic – Windows Port

A native Windows 10/11 port of **The Adventures of Captain Comic** (1988, Michael A. Denio),
reimplemented in C from the original shareware release (Revision 5).

**Port by PixelWambo – made with Claude. Version 1.1**

## Features
- Faithful game logic (verified step by step against the original DOS executable)
- Modern mode or classic mode (chosen at first start)
- Smooth scrolling, parallax backgrounds, modern jump, modern sound
- Fullscreen, CRT filter, gamepad support, remappable controls
- Save/load (5 slots), pause without menu (P)
- Cheats: infinite lives, i-frames, invincibility
- Menus in English, German, Italian, Spanish, Portuguese, Russian and Polish

<img width="804" height="380" alt="lake_modern_vs_classic" src="https://github.com/user-attachments/assets/9301f7ea-5b22-45a0-9e12-05258b892d62" />

## You need the original game files
This repository contains **no game data**. Put `CaptainComic.exe` into a folder with the
files of the freely distributed shareware version of Captain Comic (Revision 5):
`COMIC.EXE`, `*.TT2`, `*.PT`, `*.SHP`, `SYS000.EGA` … `SYS005.EGA`.

## Download:
See Releases: https://github.com/PixelWambo/captain-comic-port/releases

## Building
With MinGW-w64 (Linux cross compiler or MSYS2 on Windows):

    ./build.sh

Details: see `README.txt`.

## Credits
- Captain Comic © 1988 Michael A. Denio
- 8x8 font: public domain (Daniel Hepper / Marcel Sondaar); Polish/Cyrillic glyphs drawn for this port
