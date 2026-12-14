BAKUGAN: BATTLE BRAWLERS - PC RECOMPILATION (test build)
========================================================

A native Windows version of the Xbox 360 game, made by static recompilation.
It does NOT include the game files: you need your own copy (ISO) of "Bakugan: Battle Brawlers"
for Xbox 360, USA version.

This is a TEST build. Crashes and graphics glitches can happen, mostly in story mode. Your
reports are what gets them fixed - see "Reporting a problem" below.


REQUIREMENTS
------------
- Windows 10 (version 1803 or newer) or Windows 11, 64-bit
- DirectX 12 graphics card (up-to-date driver)
- CPU with AVX (practically any from 2011 on)
- ~3.5 GB free for the game files
- Xbox controller (or another XInput controller). The keyboard does NOT control the game yet.
  PlayStation/Switch controllers: use Steam Input or DS4Windows so they show up as an Xbox pad.


SETUP
-----
1. Extract this whole package into a folder (e.g. C:\Games\BakuganRecomp).
2. Run Bakugan.exe.
3. The first time it asks for the game's ISO: click OK, pick the .iso file and wait for the
   extraction (~1 minute). The files go to the "game" folder next to Bakugan.exe.
   (You can also extract the ISO yourself into that "game" folder; it must contain default.xex.)
4. From then on, just run Bakugan.exe.

A "different version" warning means your ISO is not the USA version this recomp was built for;
the game will most likely not work properly.


KEYS
----
- Alt+Enter or F11 : fullscreen / windowed (saved in settings.ini)
- F12              : marks the moment of a problem in the log (see below)
- Close the window : quits (the game saves by itself at its own save points)


WHERE THINGS ARE
----------------
- game\       game files extracted from your ISO
- userdata\   your saves (userdata\content\...\savegame.txt) - back this folder up!
- logs\       one log per run (the newest 30 are kept)
- bakugan.log the log of the last run
- cache\      compiled shaders (safe to delete; only makes the first time of each scene slower)


REPORTING A PROBLEM
-------------------
1. When the problem happens, press F12 (it leaves a mark in the log at that exact moment).
2. Close the game.
3. Send:
   - bakugan.log (or that session's log inside logs\);
   - if the game closed by itself with an error message: the .dmp file named in the message
     (in logs\, same name as the log);
   - a description: what you were doing (story mode? which chapter/battle? a menu?), what
     happened, and whether it happens again when you repeat it;
   - a screenshot or video if you can (Win+Shift+S or Win+Alt+R).
4. For save problems, also send the userdata\ folder (it only holds your saves).

The log contains your PC configuration (Windows, CPU, GPU, controllers) and no personal data
besides the path of the game folder.


KNOWN ISSUES
------------
- Story mode has not been fully tested start to finish yet.
- The first time a scene shows up there can be a short hitch (shaders compiling); it is
  smoother from the second time on (cache\).
- On non-16:9 monitors the image is stretched.
- Networking (System Link / online) does not work.


Bakugan is a trademark of its respective owners. This project is not affiliated with Activision,
Spin Master or Sega Toys. Third-party components: see THIRD-PARTY-NOTICES.txt.
