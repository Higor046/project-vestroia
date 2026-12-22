PROJECT VESTROIA - BAKUGAN: BATTLE BRAWLERS FOR PC (test build)
===============================================================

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
- Keyboard and mouse, or a controller: Xbox, PS4 (DualShock 4) or PS5 (DualSense), over USB or Bluetooth - PlayStation
  pads work directly, no DS4Windows needed (DS4Windows/Steam Input also work). The launcher's
  Options pick the button icons (Xbox, PlayStation or keyboard and mouse; automatic follows
  what is in use).


SETUP
-----
1. Extract this whole package into a folder (e.g. C:\Games\ProjectVestroia).
2. Run ProjectVestroia.exe (the launcher).
3. In "Install game", click "Choose the ISO...", pick the .iso file and wait for the
   extraction (~1 minute). The files go to the "game" folder next to the executables.
   (You can also extract the ISO yourself into that "game" folder; it must contain default.xex.)
4. Click PLAY. The launcher's "Options" page has fullscreen, VSync, window size, volume and
   language.

A "different version" warning means your ISO is not the USA version this recomp was built for;
the game will most likely not work properly.


KEYBOARD AND MOUSE
------------------
The whole game works with keyboard and mouse, alone or together with a controller.
- Title screen     : any key or button
- Menus and cards  : point and click (right button goes back, wheel scrolls), or WASD/arrows,
                     Enter confirms, Backspace goes back, R and F for X and Y, Q/E for LB/RB
- Aiming           : move the mouse (hold the right button to zoom, left = lock), or WASD and Space;
                     F or a wheel click opens the Gate Card
- Gate Card        : click the arrows beside the card (or the card) to change it, or Q/E, wheel, Left/Right
- Power            : pick the Bakugan and keep holding the left button (or Space); let go when the
                     rings of the sight line up
- Steering         : W accelerates, S brakes, A/D turn, Q/E sharp turn
- Minigames        : each one can be played with the keyboard or the mouse, your choice
Keys, sensitivity and keyboard/mouse per minigame: "Options > Keyboard and mouse" in the
launcher, or Esc > "Keyboard and mouse" in the game. Players can be separated there too:
keyboard = player 1, controllers = players 2 to 4.


OTHER KEYS
----------
- Alt+Enter or F11 : fullscreen / windowed (saved in settings.ini)
- F12              : marks the moment of a problem in the log (see below)
- Esc, F1, the PS/Xbox button or SHARE+OPTIONS (BACK+START): pause menu and options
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
3. In the launcher, open "Report a problem", describe what happened and click "Create report".
   It makes a .zip on your Desktop with the log, the .dmp (if the game closed with an error),
   your settings and your description (and your saves, if you tick that box). Send that .zip.
   Or, to do it by hand, send:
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
