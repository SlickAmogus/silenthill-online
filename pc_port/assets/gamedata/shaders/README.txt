Post-process looks for the PC port (Post Process option).

slang/ holds RetroArch shader presets copied unchanged from libretro's
slang-shaders collection (https://github.com/libretro/slang-shaders,
commit 04d615b86b236e391a12306cb5feefc68d408e3c), only the presets the game
offers and the files they load. They run through librashader
(https://github.com/SnowflakePowered/librashader, MPL-2.0, see
licenses/LICENSE-librashader.txt), loaded at run time from librashader.dll
beside the game; without it the built-in looks are used.

Each shader keeps its own license, stated at the top of its file:
  crt/crt-guest-advanced-hd   guest(r), GPL v2 or later
  crt/crt-royale              TroggleMonkey, GPL v2 or later (blurs, include: MIT)
  crt/crt-geom                cgwg, Themaister and DOLLS, GPL v2 or later
  crt/crt-lottes              Timothy Lottes, public domain
  scanlines/res-independent-scanlines   RiskyJumps, public domain
  film/film-grain             Martins Upitis, Creative Commons Attribution 3.0
  sharpen/adaptive-sharpen    bacondither, BSD 2-clause
  sharpen/cheap-sharpen       Hyllian, MIT
  vhs/vhs_mpalko              adapted by hunterk from mpalko's "VHS Compression"
                              Shadertoy (shadertoy.com/view/tsfXWj)
  vhs/gristleVHS              torridgristle
  vhs/ntsc-vcr                Themaister's NTSC passes (ntsc/), hunterk's "Loose
                              Connection" static pass from drmelon's and ryk's
                              Shadertoys, image-adjustment (public domain)
  vhs/mudlord-pal-vhs         mudlord
The VHS presets and the NTSC passes carry no license statement of their own;
they are included unchanged with credit to their authors, as published in the
libretro collection. Shadertoy shaders default to CC BY-NC-SA 3.0.
