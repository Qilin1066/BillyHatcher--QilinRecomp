# Changelog

## [Unreleased]

- This update builds the whole game once more, as at the first start; your saves and settings stay as they are.
- The European disc: the game is told the language and the 60 Hz choice from the settings, instead of stopping when it asks.
- Closing the game while it saves to a slow drive no longer loses the save.
- Restarting the game from the settings menu in the middle of a save lets the save finish first, and the memory cards can't be changed there until it has.
- Android: saves are restored only once the game you just left has closed, so its last save no longer replaces them.
- Android: uninstalling the app offers to keep your saves.
- Android: when another app's window (a floating panel, a chat bubble, the other half of a split screen) keeps the focus, a touch on the picture goes on with the game, and the picture says why it stands still.
- Android: after a quick switch to another app and back, the picture goes to the new surface the system gives the game.
- Android: the picture fills the whole screen from the start, without the system's bars over it.
- Phones and tablets: when the system runs short of memory, the game gives back what it can do without.
- A leftover of a scene that is gone (a texture, a palette, a model outside the memory) no longer ends the game: it is left out, and the log says so.
- A window whose picture stays black: closed within a minute, the next start leaves other programs' overlays and recorders out of the game.
- A display that is unplugged or a graphics driver being changed, so that the window can't be drawn into for a moment, no longer ends the game.
- Steam Deck: in game mode F11 leaves the game over the whole screen, where it became a blurred window, and the screen's refresh rate is left to game mode. The menu's full screen box is the desktop's setting only, and playing in game mode no longer switches it on.
- The start no longer hangs on how soon the computer sees the sound chip's timing steps: seen late every time (a virtual machine, a clock that is slow to read), they kept the window black, as on Linux before 0.5.0.
- When the graphics card stops answering, the log says why where the driver tells.
- If the settings file is found empty or cut short, your last good settings come back.
- Memory cards on a network folder or a slow drive no longer hold the game up.
- A short lack of graphics memory (a screenshot, a texture, an effect) no longer ends the game.
- Linux and macOS, and Android: some rare crashes left the game hanging. It now ends as after any other crash.
- A stick or key that hangs after the settings menu closes no longer blocks the other controls.
- Short knocks of rumble between two pictures are felt.
- Full screen taken to another monitor picks the refresh rate that suits that one.
- PNG textures and captures work in long Windows paths.
- Pictures between frames move more evenly: each is made for the refresh it is shown at. Now and then two showed the same moment.
- When the graphics card can't keep up, fewer pictures are drawn between the game's frames, so the game itself stays on time.
- Phones and iPads that are hot, and iPads in Low Power Mode, draw no more than 60 pictures a second meanwhile.
- Settings menu, Controls page: "Test the controllers" shows each controller's sticks, triggers and buttons as you move them, and its battery. Every button can be tried: the controllers leave the menu alone meanwhile, and B (Circle) held for a second ends the test.
- Sound can be switched off and on with a key or button of your choice (Controls page) or in the menu. The volume stays as it was.
- Sound: the same on both sides (mono), a balance between left and right, and a night mode that makes loud moments quieter and quiet ones louder. All are off until you choose them.
- Picture: brightness, contrast, gamma, saturation, and an aid for weak red, green or blue. All are off until you choose them.
- Display page: a "Balanced" button between "Low-end" and the fast one, and "Least delay" for the shortest way from your press to the picture.
- F3 also says what holds the frame rate back: the graphics card or the processor.
- A single Joy-Con held sideways and an arcade stick can be played with without setting anything up.
- Android: choose where each touch control sits before playing.
- Android: the phone itself can rumble while you play by touch, without a controller. The switch is on the menu's Controls page, off at first. "Feel each press" makes the touch buttons tick, and is off by default.
- The settings menu needs less of the processor and graphics card while you don't touch it, and so does the F3 readout.
- Shaders that were compiled while you play are saved in the menu and after you quit, not in the middle of play, and the window closes at once.
- SMAA, FSR and the pictures between frames give their graphics memory back soon after you switch them off.
- Grey textures take a quarter or half of the graphics memory they took, with the same picture.
- A little less work for the graphics card where the game copies its picture; the picture is the same.
- Texture packs take less work to load, and screenshots and dumped textures are smaller files.
- When a start stays black, the log also names what the game waits for in the console's own set-up steps. It left out the one that kept Linux and the Steam Deck black before 0.5.0.
- A troubleshooting page (docs/troubleshooting.md): what the launcher's and the game's messages mean and what helps.
- Sound: when the system changes to another playback device (a Bluetooth headset connecting), the game no longer stands still until that one is open.
- Setting the game up in Recomp Launcher, or with `--setup`, says at once, not minutes later, that Vulkan 1.3 or room on the drive is missing. A folder with too long a path is named as the reason when a build fails.
- Linux: started by a program that is an AppImage, the launcher no longer takes that program's libraries for a missing graphics driver.
- Linux: the game is compiled for one C library version (2.35) instead of your system's own. It keeps starting after Bazzite, Silverblue or SteamOS go back to an earlier image, and inside a Flatpak's or Steam's container.
- Linux on ARM64: the game is compiled for every ARM64 processor, not for the one yours is known as. Where the system doesn't offer all that processor's instructions (some Snapdragons), such a game ends with "illegal instruction".
- Linux and Steam Deck: the downloads read Nintendo's Switch 2 controllers by USB cable (they need the system's libusb, and leave to open the controller, which the `steam-devices` rules give).
- The launcher says where the compiled files go as you choose your disc, and lets you pick another folder there.
- Reports leave out your account name in Windows' short form (`ALICES~1`), where the home folder is reached by a link, and where the name has accents, too.
- When the game froze and Windows closed it, the launcher says so.
- "This download is incomplete" is said only when a file is gone. A file that an antivirus holds for a moment is waited for.
- The launcher starts faster from FAT and exFAT drives (many USB sticks and cards): the game's files are no longer read whole each time.
- Files that Finder or Explorer leave in the download's folder no longer have the game built again.
- The launcher also takes a disc in parts named .part1 or .z01, as the README says. Building from source, the window that asks for the disc offers archives and parts too. The Android builder takes them as well, waits as long as an archive needs to be unpacked, and leaves no unpacked image behind.
- A disc image in parts whose next part isn't beside it: the message names the missing file. It said the image was cut short or damaged.
- The first press of Enter, or of a controller's A, does what the menu's highlighted button says, in its questions too, and a key held since the game answers nothing. It did nothing where a mouse or the program itself had opened the question. The same goes for the launcher.
- Launcher 48: moving the files folder, or unpacked discs, to another place no longer loses the rest of a file the drive couldn't read to its end. Such a file stays where it is, and the launcher names it.

## [0.7.0] - 2026-12-27

- A piece of the game's own code that turns numbers into text is translated in full. The game would have stopped with an error if it had come to it.
- The settings menu and the hint at the start call Back and Start by the names on your controller: View and Menu, or Create and Options, instead of an Xbox 360 controller's.
- Android: the app speaks German, French, Spanish and Italian as well as English: your phone's language, or the one chosen for the app in Android's settings.
- The settings menu, its notices and its questions speak German, French, Spanish and Italian as well as English: your system's language, or the one you choose under "The menu's language" on the Game page. If a wording reads wrong in your language, tell us and it is corrected.
- Long texts and buttons in the settings menu stay inside the window, on small screens too.
- Phones and tablets: the settings menu leaves out what only a computer has (F keys, muting for another window, sizes typed into the settings file).
- When the graphics driver is away for a while (an update can take a minute), the window waits for it and can be closed. The game ended if the driver wasn't back within a second.
- Windows: a texture pack's picture in a folder with half a character in its name (rare) is passed over; it ended the game.
- When the graphics driver stops or restarts while you play, each player keeps the same controller. Two players could find theirs swapped afterwards, by who pressed a button first.
- The first time you start the game, its language is your system's, if your disc has it. It was always English. A language you have chosen stays.
- Android: with nothing set, the picture is drawn at the game's own size and frame rate, which asks far less of the phone. Both can be raised in the settings menu; what you have set stays.
- Android: a new installation pauses the game while another app is in front: in split screen, under the notifications, on a call's screen. It goes on when you are back. "Pause when another app is in front" in the menu turns this on or off.
- Phones and tablets: the hint at the start and the list of keys name what a phone has (Back, a controller's Back + Start) instead of F1 and F11.
- Steam Deck: in game mode the game starts full screen. Its small window was enlarged and blurred.
- When the game stops with an error, the launcher offers "Save crash report": one file with the logs and your newest F9 capture, to send with a report. Nothing is sent by itself.
- Android: another game's disc image (.iso, .rvz) is refused after its first bytes, with the code on its disc. It was copied whole first.
- The game needs less of the processor, with the same pictures and sound: models that don't change are prepared once and kept, the console's matrix routines run faster, and the game's drawing commands take a shorter way to the graphics processor. Preparing a picture of a stage takes about 30% less time, one of the title about half.
- The game's own three loops that move the vertices of its animated models take about half to a third of the time, with the same result to the last bit.
- Movies on the USA disc need less of the processor: turning a frame into the picture's colours takes about a quarter of the time, with the same result to the last bit.
- Pictures of many small parts take less work: a test picture of 1,080 parts, each with its own material and place, is prepared in 11 to 28% less time.
- Sound: on a Bluetooth headset whose microphone is in use, and other devices of a low sample rate, music and voices no longer have a harsh hiss or ringing over them. Every other device sounds exactly as before.
- "Previous saves" lists each copy under the date it was made on, also after your computer's clock was ahead and then set right.
- Memory cards: a file in the card's folder that can't be read (no right to it, a damaged disk) no longer keeps the game from making or importing saves. A message names the file and says to move it away.
- Settings menu, Game page: "Disc speed" makes the loading shorter: the console's own speed (as it comes), 2x, 4x, 8x, or as fast as your device reads. At the fastest, the files before the licence screen load in about half a second instead of 2.9 s. In `billy.ini`: `[console] disc_speed`.
- After later updates the game is built again only when its code has changed. This update builds it once more.
- The launcher's download line and building time are wholly in German, French, Spanish and Italian. The time left was in English.
- The launcher calls a disc image damaged only when it is. A full drive or a folder that can't be written to is named for what it is.
- Windows: a download or update in the launcher that breaks off goes on where it stopped. It began again from the start.
- The launcher finishes an update that was cut off (a power cut, say) the next time you start it, and its leftover folder of over 1 GB is removed. A "Play ..." file to start is always there.
- The launcher's Update button finishes. 0.6.0 and 0.6.1 still stay at "Unpacking and installing..." when updating to this version, though it is in place by then: end the launcher (on Windows with Task Manager, or restart the computer) and start it again.
- The launcher waits longer for an antivirus that is still reading the game it has just built, and tries once more when one is in the way, where the build used to fail.
- The launcher says so when its folder is on a drive that was taken out during a build, or when the drive with the temporary files is the full one.
- Linux, Steam Deck, Mac and Android: on a device busy with other programs the game's work goes first, as it already did on Windows. On Android the system is also told how much time the game's pictures need, so that it gives them fast enough processor cores.
- Building leaves less on the disk: the recompiled code goes once the game is built (not on a Mac), and on Linux no second copy of it stays in your home folder.
- "Room on the disk" in the launcher also shows the download itself and what updates that didn't finish left beside it, which can be removed there.
- The launcher's line on which file to choose is in German, French, Spanish and Italian too.
- Windows: the game starts a little sooner.
- Windows: the launcher finds a disc's files in a very deep folder, on a network drive too.
- Windows: memory cards and their previous saves work with the data folder deep in other folders (about 200 characters and more). The saves couldn't be written there.
- Windows: a file with half a character in its name (rare) no longer ends the program when it lies beside a disc.
- Linux: building the game takes less time and much less room.
- Mac: Apple's Metal accepts the game's shader again. It had refused it, and nothing was drawn.
- Mac: textures seen from far away have the detail the game asks for, and the texture LOD bias setting works. Metal ignored both.
- Billy's shadow, or another picture the game draws first and then lays over the scene, no longer goes missing now and then on an NVIDIA graphics card.
- Android: when memory is short and Android ends a part of the build, that part is started again, up to twice, instead of the whole build stopping.
- Android: a copy or a build that was cut off is told of when you next open the app.
- Android: after a phone went off during a build, a game that isn't whole is built again instead of being called ready.
- Android: in split screen or an upright window the touch buttons are as wide as a thumb, at the size you chose. They had shrunk to half of that.
- Android: after Stop, the next build begins once the stopped one has really ended.
- Android: Play pressed right after leaving the game, or twice, works. The new game could be closed together with the last one.
- Android: plain messages, with what to do, when the game has to be built first, when an SD card or USB drive is taken out during a copy, and when the phone doesn't give the app its storage. In that case the app asked for the game again; it now says that your game is still there.
- Android: a saves file that was cut off while it was copied is always refused, and your saves stay as they are. One cut exactly between two files was taken for whole, and only the saves before the cut came back.
- Android: up to six of the game's files are compiled at once, as far as the phone's memory allows. Many phones compiled only one or two at a time.
- Android: the screen is asked for the rate of the game's pictures (with the frame rate at the game's own, 60 or a number of yours). A 90 Hz screen can then show each for the same time.
- Android: graphics work that can wait stays off the phone's fastest cores, which are left to the game.
- Leftover files of up to 100 MB in the data folder, from a game that ended while it saved its compiled shaders, are removed.
- The download has the full licence texts of the Vulkan headers.
- A `gamecontrollerdb.txt` saved in Windows' Notepad is read in full. One saved as "Unicode" gave no layouts, one saved as "UTF-8 with BOM" lost its first.
- The screen may turn off, as in other programs, once the game has been paused and untouched for a minute: its menu is open or it waits behind another window. The game kept it lit, on a phone until the battery was empty. The game and its sound wait where they were.
- Android: while the phone's battery saver is on, or Android's battery mode is chosen for this game, no more than 60 pictures a second are shown, whatever the frame rate setting says. The menu says so.

## [0.6.1] - 2026-12-25

- Saves: a save that a virus scanner, a cloud program or a backup has open just as the game starts is waited for, and is no longer taken for one that isn't there. That made a second save file beside it (its name ending in `~2`), and from the next start on the game went back to the old one. If the file stays held, the game says which one it is on screen, makes no new save in its place, and has it again at the next start.
- Saves: if you have such a pair, the game now uses the one that was saved last. It says so on screen, the menu's Memory cards shows which file is in use, and neither file is ever deleted by itself. To go back to the other one, delete the one in use there (a copy of it is kept).
- Phones, tablets and iPads: leaving the game for another app or the home screen stops it properly again. The picture, the sound and the game's time stand still, after a save under way is finished (three seconds at most), your settings are written at once, and the game goes on where it was when you come back. The system's message that the app is leaving didn't reach the game before.
- Android: closing the app from the list of recent apps gives the game up to five seconds to finish what it is writing, instead of one.
- The launcher (now version 42), on Linux: started from another launcher that is an AppImage, the build and the game no longer get that program's own libraries; the bundled compiler ignores a developer's include and library settings; when the system's security rules (SELinux, AppArmor) refuse to start the compiler, the message says so; on Bazzite and Fedora Atomic it suggests rpm-ostree for Vulkan, and a disc kept in the download folder is found again after the folder is moved.
- Plainer words for the European and Japanese discs (experimental) and for surround sound.
- RecompLauncher shows a plain disc image (.iso or .gcm) that matches Redump's record of the USA or European disc as verified.

## [0.6.0] - 2026-12-25

### Brought over from the other QilinRecomp games

- Android: importing saves is all or nothing. If the phone runs full or a file can't be replaced half-way, the saves you had are put back, and a folder where a save belongs is left alone.
- A frame no longer hangs now and then when the game changes a texture while it is being read.
- Starting the game again (a reset, a change of settings) also works from a long path on a network folder.
- Android: a controller's rumble works; the app hadn't asked for the permission it needs.
- See-through cut-outs in the picture are asked of the graphics driver in the way Vulkan 1.3 requires; a strict driver could refuse them.
- A thread the game ends from an interrupt's work while it is held ends properly.
- Short timed waits of the game are no longer mistaken for idling. (It takes effect when the game is built again.)
- Closing the window, quitting, Ctrl+C and logging off let a save being written finish; on a phone or an iPad, so does leaving the app.
- The drive's messages are the right ones: with the disc image gone, another disc in its place or a read error, the game shows its own "no disc", "wrong disc" or "couldn't be read" screen and carries on when the image is back. The numbers were in the wrong order.
- Running short of graphics memory no longer ends the game: a resolution or anti-aliasing setting that doesn't fit is put back, with a message.
- Running short of memory, or a thread the system refuses, is waited out instead of ending the game.
- A sound device chosen by name and unplugged no longer leaves the game silent, and a device that refuses is asked ever more rarely instead of several times a second.
- When the computer can't keep up, a little more sound is held so it stops crackling, and less again once it is well.
- A Bluetooth headset waking up no longer stops the picture.
- The controller works in the settings menu every time it is opened, not just the first.
- Back + Start opens the menu without the game seeing either button. The hint about it shows at the first start only.
- The game can pause when its window loses the focus, when the computer slept, or when a controller disconnects: `pause_asleep` is on, `pause_unfocused` and `pause_on_disconnect` are off until you tick them in the menu.
- The game goes on while its window is moved or resized on Windows, and the window comes back where it was, at its size, or maximised.
- After a start that never showed a picture, the next one leaves other programs' Vulkan overlays out, the usual cause of a black window. The log names the overlays it finds.
- If the best graphics card's driver won't start, the next card is tried; a software renderer comes last; and a card below Vulkan 1.3 is told what it has and what it lacks. The menu says why a chosen card isn't used, and tells two cards of one name apart.
- FSR 3 is off, with the reason, on graphics hardware its passes don't fit, and turning it on no longer waits at the first 3D scene.
- FSR 1 upscaling has clean edges at the border of the picture.
- New textures and pictures are made ahead of time and share memory, so fewer first appearances cost a frame.
- A frame in which nothing moved is shown again instead of drawn again when pictures are made between frames.
- With pictures between frames, a texture that turns in place (a rotor, a spinning mark) turns smoothly instead of shrinking and wandering a little.
- The pipeline cache is checked before a driver sees it, and leftovers of an interrupted write are cleaned up.
- A window surface that is gone for a while (a phone call, a locked screen, a driver update) is waited for.
- Disc images can be in a `.zip`, `.7z`, `.gz`, `.xz`, `.zst` or `.bz2`, in parts (`.001`, `.part1`, `.z01`), or be `.tgc` or NKit images. Damaged ones are refused with the reason, never with a hang.
- Android: the game builds faster, several files at once where the phone's memory allows it. What is compiled is kept, so a stopped or failed build, or an update, goes on from there.
- Android: the build goes on with the screen off or another app in front, with a notification that shows how far it is, and **Stop build** stops it.
- Android: a build stopped for want of memory goes on one file at a time, or says so; the app checks the room as Android counts it.
- Android: the app says why the game ended if it didn't end by itself, and which Vulkan version the phone has when that isn't enough.
- Android: **Export saves** and **Import saves** in the app put the memory cards, previous saves and settings into a zip and bring them back.
- The launcher is new (40): the big files can go to another folder or drive, split disc images are joined, the window speaks German, French, Spanish and Italian, and a stopped download goes on where it was. The first start after this update compiles the game once in full.
- The downloads' README covers the Steam Deck, USB sticks and Windows 11's Smart App Control, and the downloads leave out debug information nobody needs.
- The menu has **Open the data folder** and **Copy details for a report**.
- On Linux, a controller that is there but may not be read by this account is named, with what to do.
- Two sound devices of one name are listed apart; Alt+Enter works with the keypad's Enter too.
- `billy.ini` isn't written when nothing changed, and an edit made while the game runs is kept as `billy.ini.edited`.
- A crash says what happened and where, in a message on screen and in the log, also when memory ran out or the program aborted. The log also says what the computer is, which settings differ from the defaults, when the graphics card hangs, and when no frame reaches the window; it never holds the game up, and the game survives its log's reader going away.
- The game's code is generated a little better: more waiting loops are recognised by proof, so they rest the processor, and more of the compiler's jump tables are read. The first start after this update builds the game again.
- Restoring an earlier save can no longer happen twice: a crash or a power cut in the middle of it put the old save back again at the next start, over newer progress. One that couldn't finish because another program held the save is tried again at the next start, and the menu can cancel it.
- The window's images refused for a moment on a computer (the screen changing mode, another program full screen) and a frame the graphics card has no memory for just then are tried again instead of ending the game.
- Two waits that could last for ever are gone: a graphics interrupt that came before the game switched it on is delivered, and a thread stopped from inside an interrupt stops when the interrupt is over.
- A list of drawing commands at an impossible address is skipped, with a line in the log, instead of ending the game.
- Settings can be saved when their file is marked read-only (copied from a disc or an archive).
- Signing out, restarting or shutting down Windows with the game open ends it properly: the save, the settings and the pipelines are kept. It was simply ended before.
- A crash waits up to two seconds for a save that is being written at that moment.
- When the graphics driver stops or restarts while you play (a driver update, an overheating card, a PC woken from sleep), the game parks, lets a save finish, starts drawing again on the restarted driver and goes on where it was. Before, it ended there and what wasn't saved was lost. If it happens three times in two minutes, the game says so and closes.
- Android 15: the app's own screen keeps clear of the status bar, the navigation bar and the camera's cut-out.
- Two identical controllers without a serial number keep their players at the next start. They could change over, by the order the system listed them in.
- A controller whose unplugging the system never reported (a hub pulled out, a Bluetooth link lost in sleep) no longer stays at its place, dead.
- Rumble is stopped too when the controller answered its start with an error.
- F9 just before quitting: the capture is written with the pictures it has.
- "Look at the picture": the button that brings the menu back no longer presses what is chosen there.
- After a reset the launcher's run.log goes on, and a game in a very deep folder can restart (Windows).
- Each graphics card keeps its own pipeline cache: on a computer with two, changing between them no longer throws the other's away.
- The game pauses when the screens go dark, with "Pause when the computer has slept" on (Windows).
- The settings menu can be made larger or smaller (75 to 200%), has picture presets (Low-end, Desktop), "Picture back to the defaults", "Save a screenshot" and a button to try the rumble; "Back to the defaults" for the controls asks first.
- A picture shown smaller than it's drawn is averaged as light adds up: thin bright lines keep their brightness.
- Full screen: a change of vsync chooses the display's mode again, and on a Mac's Retina display a mode at a quarter of the pixels is no longer taken.
- Android: the touch controls step aside while a controller is used, and their size and strength can be set in the app.
- Texture packs made for Dolphin load as they are, with their own file names (`tex1_...`).
- Android: "Remove the game from this device" frees the disc copy's and the build's space; the saves stay.

### Floating point

- The floating-point estimates (`fres`, `frsqrte`, `ps_res`, `ps_rsqrte`), `stfs` and `psq_st`'s conversions, `lfs` of a NaN, the 25-bit rounding and the single multiply-add's one rounding are now the author's own code, from AV-Flipper QilinRecomp, in place of code adapted from Dolphin (GPL-2.0-or-later); the `frsqrte` test values from Dolphin's unit tests are replaced by Andrew Church's, on which no copyright is claimed (`docs/provenance.md`). Compared bit for bit with the old code, everything gives the same results but one case, where the old one was wrong: a single multiply-add with a double operand whose terms nearly cancel and leave a result exactly half way between two singles was sometimes rounded to the wrong neighbour. Releases before this one contain the old code.

### Saves and captures

- Settings, F9 captures and F12 screenshots are written on a thread of their own. F3, F11, closing the menu, the window's size at exit and the game changing its sound or video mode each wrote billy.ini with a disk sync on the thread that presents the picture; an F9 capture wrote its archive (megabytes) and F12 encoded and synced its PNG there too, so the game stopped for the write. Only the newest of several settings saves waiting is written. Failures are still said on screen. The writes are waited for when the program ends, restarts or stops on an error.
- An F9 capture's pictures are made into PNGs on the file thread with the archive, no longer on the thread that presents: each of the four took about 16 ms there at 1920x1080, between the frames being captured. The archive is the same, byte for byte. The pictures kept for it are held to 96 MB; past that the rest are made into PNGs as they are taken, as before, and the log says so once.

### Graphics

- A copy of the frame buffer in RGB565 or RGB5A3 has exactly the colours of a texture with the same bits: the top bits repeated below, no longer the nearest fraction of 31 or 63 (one step of 255 in some values).
- A half-size copy with the vertical filter on keeps each line it reads inside the copied area, so its first and last rows are filtered as the rest. The box of four pixels could reach a line too far there.
- The graphics shaders, the recorder's lights, viewport, depth range and fog terms, and the table that makes logic operations by blending are now the author's own code, starting from AV-Flipper QilinRecomp's, in place of versions that may have been adapted from Dolphin's (GPL-2.0-or-later; `docs/provenance.md`). Releases before this one contain the old code. The render test checks them case by case: lights, texture coordinates, the texture environment, indirect textures, fog, Z textures, decals, lines and points, 16-bit colour and depth, and every copy format.
- Half aspect (GXSetFieldMode) halves the height of lines only; points keep their size, as in the console's library.
- A mirrored viewport (a negative width or height) lands exactly where the plain one does, no longer a sixth of a console pixel off, and a 16-bit depth copy is right in both of the formats games ask for it in.
- On graphics cards without logic operations, the ones made by blending are right for black and white in all but two cases (or-reverse and nand).
- Renderer: a vertex format written through one of the command processor's register aliases (0x58 for 0x50, 0x7B for 0x73, as the console decodes them) now takes effect, in the decoder and in the display-list copier alike; it was stored where nothing read it, and the next draw's vertices were misread.
- Recording the game's frames takes less of the GPU thread's time: about 9-11% less in a captured stage frame (1165 draws, 65,000 vertices) and the title screen, the picture unchanged. The frame's vertices and indices grow without a call for every primitive, the vertex decoders skip their index checks where every array they read holds as many elements as an index can number, and the decode checks and the rare formats' reader no longer weigh on the usual path.
- `--bench-record` also gives the recording thread's CPU time (median, lower quarter, fastest), which a busy machine moves less than the clock's times.
- Pipelines: the ones first met in the last 20 s before the program ended (the window closed, the game's own end, a reset) are written to `pipelines.keys` as it ends; they were lost, and compiled again at the next start. The end's save and the periodic one now take turns, so the two can't write the file at once.
- The TEV fragment shaders' SPIR-V is valid: the four TEV registers had the state block's array type, whose ArrayStride SPIR-V allows only in blocks, so the Vulkan validation layers rejected the per-stage-count shader modules (VUID-StandaloneSpirv-None-10684) and a strict driver could refuse them. The render test now runs with 0 validation errors.
- An indirect texture matrix's scale (GXSetIndTexMtx) is read in all six of its bits. The top bit was dropped, so a scale of 2^15 or more drew as about 2^-17 (no offset) and the largest scales wrapped; scales of 2^24 and up now leave no offset in the coordinate's 24 bits, as on the console. The first use of each indirect set-up is logged ("gx: indirect: ..."). `billyhatcher_render_test` checks it.
- Each display list is copied as the game sends the call to it, and the GPU thread draws the copy, as the console's GPU reads it just after the call. The GPU thread can trail the game, and a list the game freed or rebuilt meanwhile was read as it was by then (cleared, it stopped the game with "unknown command"). `BILLY_GPU_COPY_LISTS=0` reads lists from memory as before.
- Fog that thickens toward the screen's sides (range fog) follows the game's own table instead of a guessed curve, measured from the right place on the screen. The table's factors (256 and up) multiply the fog's distance; they divided it, which thinned the fog at the sides instead.
- The 16-bit depth mode keeps 16 bits of depth, as the console does; dithering comes after fog.
- Textures preloaded into texture memory, palettes kept high in texture memory, decals drawn flat on the surface under them (co-planar drawing) and the indirect-texture LOD option are now handled; several things that stopped the game (a preload, an unknown texture format, a display list calling another, palettes past the end of texture memory) now draw on and are logged.
- Indirect-texture effects that use the smaller offset formats take the offset from the high bits of each byte and the bump alpha from the low ones, as the console's library documents them. The game uses neither.
- Models no longer show black or random-coloured specks where a normal is missing or a spot or specular light sits exactly on a vertex.
- Point sprites show their whole texture across the point instead of one colour. Depth textures take the last texture stage's texel.
- Pictures drawn into a 16-bit (RGB565) frame buffer, and copies made from it, have the console's colour depth; screen clears store the frame buffer's reduced colour depth too, so cleared areas match drawn ones in effects that copy the screen.
- Textures drawn smaller than their size use the game's own minifying filter. Drawing while the frame buffer is set up for a depth copy keeps its depth testing. With FSR 3 upscaling, lines and points keep their size.
- A texture whose mipmaps would run past the end of memory no longer stops the game.
- Lines and points are now drawn at their real thickness on every graphics card, including phones, the Raspberry Pi and Macs, which drew them 1 pixel thin before; thick lines and big points are no longer cut down at high resolutions.
- Lines widen the way the GameCube widens them; textures on lines and points line up as on the console.
- Effects made from copies of the screen (blurs, heat shimmer) no longer pick up the TV gamma setting.
- Colours from stacked texture effects round as on the console.
- The 16-bit colour mode used with antialiasing is now dithered as on the console, so it shows less banding.
- Fixed black specks on some shiny (environment-mapped) surfaces.
- The anisotropic filtering setting no longer blurs pixel-art textures such as text and HUD icons.
- Clearing the screen is faster on phones and the Raspberry Pi.
- Fixed wrong colours after a scene switches pixel formats with a depth copy in between.

### Display and controls

- Pictures between frames: a model stretched at an angle to its own axes keeps its size as it turns. Its matrix was blended number by number, which shrinks what turns between two of the game's frames (by 1% at 16 degrees, by half at 120); it is now split into a rotation and a stretch, as in Mario Kart: Double Dash, where players saw it on the karts' wheels. Not seen in this game here.
- The mouse cursor hides after three seconds without the mouse over the game's window, and comes back when it moves, clicks or scrolls, or leaves the window.
- Press F12 to save a screenshot to the `screenshots` folder in the data folder. Screenshots and capture pictures are tagged as sRGB.
- The window opens at the size you last left it, and is kept inside the screen, also when moved to a smaller monitor.
- With integer scaling and automatic resolution, the game is drawn at exactly the size it is shown: sharper and cheaper. A render resolution above the window's is downsampled properly instead of shimmering.
- Vsync off on a variable-refresh (G-Sync/FreeSync) display keeps variable refresh working; triple buffering really uses three images; a minimised game no longer keeps the GPU busy; older drivers that name no preferred pixel format start.
- Pictures between frames no longer jump back when a game frame arrives late, including with no delay.
- Original display mode also uses the console's draw distance; your own comes back when you leave it.
- The controller's back paddles, Share/Capture button and touchpad can be bound. Two identical controllers are told apart in the menu. On Nintendo-layout controllers, A confirms and B goes back in the menu, as in the game. A trigger resting slightly pressed no longer loses quick squeezes.
- Touch controls: each stick comes whole from the touch stick or the controller, whichever is pushed further, and responds from the first bit of travel like a controller's.
- The HUD stays clear of notches and rounded screen corners, and custom HUD insets with the HUD in the middle no longer push parts too far on very wide screens.
- Phones and tablets: menu changes are saved as soon as you switch away from the game.
- The menu: closing it while typing a number no longer leaves the keyboard or held keys behind; binding a reserved key says so; the vsync box says when Unlimited turns vsync off; the frame-time readout names pictures between frames, and its lows cover the last 20 seconds at any refresh rate.
- A settings file that is a link stays a link when saved; on Linux and macOS it keeps its permissions.
- Smooth motion (pictures between frames) now works with PAL discs and keeps an even pace instead of stalling near the end of each frame; frames are timed as they arrive, not after they are drawn.
- A PAL game on a 60 Hz display now gets pictures between frames too.
- Camera cuts that change the zoom or the view distance are no longer blended into a smear.
- Menus that show a model in a small window are no longer stretched in widescreen.
- Pictures the game draws directly, without the GPU, are shown at their own 4:3 shape.
- After resizing the window or changing the aspect, the picture takes its new shape at once instead of up to a second later.
- With the frame rate set to Unlimited, opening the menu no longer hitches or runs a core flat out.
- The sharpness slider now shows when FSR 3 is on; About credits FidelityFX Super Resolution 3.
- The frame-rate note and the timing readout no longer report pictures between frames when none are being made.
- A custom frame rate above the display's, with vsync on, now moves evenly.
- Developer: BILLY_DUMP_SIZE and BILLY_DUMP_COUNT, presented-only dump counting, and tools/frame_dump for picture regression checks against your own references.
- Quick button taps between two frames are no longer missed, on controllers and on the touch controls.
- The camera (C-stick) now turns with the full travel of the right stick instead of hitting full speed two thirds of the way.
- A worn trigger that rests slightly pressed no longer reads as held all the time; a low trigger threshold no longer leaves L or R stuck pressed.
- A resting thumb on a touch stick no longer keeps the game from its controls after the menu.
- A controller plugged in after another was unplugged takes that player's place instead of becoming a new player.
- Screenshots are read back correctly on GPUs that need the extra sync step.
- Fixed a possible hang when the game checks for a Game Boy Advance link.
- The settings menu's explanations wrap at the window's edge instead of running off it in a small window.
- The memory card list keeps the Export and Delete buttons, the block count and the save time in full in a narrow window; the delete question fits the screen and a controller's back button answers it with "Keep it".
- On a 21:9 or wider picture the dialogue box (with its button icon) keeps its shape about the middle with its text, instead of stretching to the screen's edges.
- On a wider picture, the dark oval behind the Battle timer keeps its shape behind the numbers instead of stretching across the middle; the line between the players' screens still reaches the edges.
- Developer: deterministic check runs no longer stand still for 15 seconds at each load; tools/frame_dump checks the settings menu's pages, records references for new points alone (`--add`) and runs several checks at once (`--jobs`); `BILLY_HUD_LOG` shows how the HUD is placed on wide pictures.

### Sound

- The DSP's address registers, product rounding, sample reading and ROM mixers, and its boot and control, are now the author's own code in place of versions that may have been adapted from Dolphin's (GPL-2.0-or-later; `docs/provenance.md`). Releases before this one contain the old code. A new test drives the DSP's start, its loader, a switch of tasks and what must stop with a message.
- After a hitch the sound fades out and back in instead of clicking, comes back about 40 ms sooner, and no longer stutters while catching up; dropping late sound crossfades instead of jumping.
- Sound runs on the GameCube's own audio clock (32028 Hz rather than a round 32000), so music and effects keep time with the game instead of drifting 0.09% slow, and reach the speakers 5 ms sooner. After a long hitch no slice of sound is dropped.
- Sounds that use the console's high-quality resampler, the audio interface's timed interrupt and several DSP register uses no longer stop the game.
- Unplug your chosen audio device and plug it back in, and sound goes back to it within seconds; after an audio failure your chosen device is tried first. No click when the audio buffer is trimmed.
- Simulated surround's rear channels cover 100 Hz–7 kHz with proper edges, keeping bass and hiss out of the rear speakers.
- Exclusive sound mode (Windows): follows a change of default device or an unplugged device at once, keeps playing through short driver hiccups, places speakers correctly on devices that report no layout, applies Windows volume within a tenth of a second, and gives plain error messages.
- Sound: when the game switches its audio rate (32 to 48 kHz and back), the sound already queued is converted and plays on, surround included, instead of dropping out for a moment.
- Sound: going to the background (iPad, iPhone, Android) fades the sound out and back in instead of clicking; going back to your chosen sound device and quitting fade out too.
- Exclusive sound mode (Windows): follows Windows' volume and mute the moment they change, smoothly instead of in clicking steps; starts at Windows' volume instead of a blip at full; fades out when it stops.
- The console's Dolby Surround encoding (AX's surround encoder) no longer stops the game.
- 8-bit sound samples are read as signed, as on the console (a voice with an unusual gain played distorted).
- Developer: with BILLY_AX=lifted and check, voices on the high-quality resampler and the surround encoder play instead of stopping the game, using a coefficient ROM stand-in of our own; BILLY_AX=check and billyhatcher_dsp_bench --compare now compare such runs instead of skipping them.

### Saves and the console

- A memory card manager on the Game page: each card's saves with name, size and date; export a save as .gci, import .gci, .gcs (GameShark/Action Replay) or .sav (MaxDrive), delete (kept in the save history), and put card B in or take it out.
- .gcs and .sav saves dropped into a card folder are converted to .gci, keeping the original. Saves the card can't use, a full disk and other save problems are now shown on screen, not only in billy.log.
- A missing disc image no longer stops the game: it shows its own disc message and carries on when the image is back.
- A controller's trigger rest position is kept across the game's controller resets; hold X+Y+Start for 3 seconds to recalibrate, as on a real controller. Rumble stops when the console is reset.
- Saves copied in from other card managers are found; a save file replaced in the card folder while the game runs is read as it now is; read-only save files can be saved over, deleted and restored on Windows; your own `.tmp` files in the card folder are left alone.
- A save replaced while the card was out by a copy of another save, or grown too big for the card, is left off the card with a note in `billy.log` instead of mixing up saves; a new save no longer overwrites a file copied into the folder at the same moment.
- Restoring a save no longer fails when the game saved again before restarting, and restores cut short no longer pile up and eventually stop every restore.
- The game's timing and the translated code's time base are one clock: no jump after the settings menu has been open.
- After the game resets itself it knows it was a reset, as on the console; a shutdown request closes the game cleanly. Resetting on Linux and macOS no longer carries the old process's sound and GPU devices into the new one. A thread cancelled from an interrupt no longer freezes the game.
- European release: the console starts at 50 Hz until the game picks its video mode.
- `billy.log` keeps its last lines across a restart from the menu; the Japanese release's console text is readable; crash reports name the game's memory address; SDK error messages show their values.
- A save being written when you reset or quit to the menu is now finished in full instead of lost.
- Saves on the memory card show the real date and time, even after the game was paused in the menu or the PC slept.
- Resetting no longer leaves a sound playing while the game shuts down, and no longer stops the program if a part of the game is slow to finish.
- The PAL 60 Hz choice is kept in the console settings where the game expects it, and changing it takes effect at once.
- Less CPU use while idle on PCs where Windows' high-resolution timer isn't available.
- Fixed a possible crash when the game starts a new audio-memory transfer while its interrupts are off.
- Fixed a crash when a hardware interrupt arrives that the game has no handler for.

### Recompiler

- Game code using the overflow-checking arithmetic, the string loads and stores, `mcrfs`, the processor version register, the locked cache's DMA, or the floating-point and paired-single record forms is translated instead of stopping the game when reached; NaN compares record the console's invalid-operation flags.
- DSP microcode: status flags tested after a conditionally skipped return or jump, or after a call into the DSP ROM, are no longer dropped.
- Code that switches the floating-point rounding mode no longer stops the game with an "unsupported FPSCR" error; the rounding mode is honoured.
- Code that turns off the GameCube's flush-to-zero mode now gets tiny (denormal) values as the console does, rather than zeros.
- A floating-point exception handler the game installs (OS_ERROR_FPE) is now switched on in every thread and called with the thread's saved state, instead of being ignored.
- The game's code runs faster in busy scenes: the translated code no longer re-reads a status flag the game never sets, or its two fixed data base registers, around every function call.
- Integer-to-float conversions inside loops (the sound's filters, among others) no longer wait for the stack each time: the translated code takes the converted value straight from the register it was stored from, also across the loop's own small branches and its stores to other memory.

### Discs

- A disc image the host reads slower than the console's drive (on a hard disk, not yet in the system's cache) no longer freezes the game: the read's end comes later, as with a slower drive, while the game, its sound and its pictures carry on. On a cold copy of the image the game's thread stood still for 4.0 s in the first 50 s (one read 1.7 s); now 0.03 s. Reads still end in the same order. `BILLY_DVD_HOST_WAIT=1` brings back the old wait (deterministic runs always use it); `BILLY_DVD_TRACE=1` logs each read's host time and wait.
- GCZ images: each block's checksum is checked, so a damaged block is reported instead of read as wrong game data; images of stored blocks read faster.
- WIA and RVZ images whose raw data starts partway into a block are read; images from Dolphin's early pre-release versions, whose layout differs, are refused with a message to convert them again.
- An NKit image's message says how to restore it. An extracted disc folder without its `files` folder, or with a file in its place, is said plainly.
- `qilin-disc dol` no longer destroys the disc image when given it as the output, and a failed copy leaves an earlier `main.dol` as it was. Windows: extracting into deep folders (over 260 characters) works.
- A compressed disc image that can't be read (failing drive, file cut short) now says why.
- A failed extraction no longer leaves behind empty folders it created.

### Launcher and downloads

- The macOS download is built for macOS 14.5 as documented (it was built for the build machine's macOS), its app says so, and a macOS update needing a newer macOS is refused before it replaces anything.
- Android: Cancel during the disc check stops at once.
- qilin-disc reports a failed write to its output instead of leaving a cut-short file.
- Windows: the launcher finds a disc image or Dolphin at a path over 260 characters, and Dolphin from a quoted PATH entry.
- The start-up cleanup no longer removes a folder of yours whose name only looks like an update folder, and two launchers on one download no longer delete each other's update files. An update already installed by another launcher is not installed again.
- Stopping an update goes back to the update offer and says nothing was changed; after an update the launcher reopens on your game and says so if the new version doesn't start; an incomplete installation is found before downloading.
- macOS: the launcher asks you to move the app to Applications before updating from a temporary copy; saves made through the launcher and RecompLauncher go to the right folder again.
- RecompLauncher: stopping setup also stops the compilers it started, and launcher updates are left to RecompLauncher.
- The disc path box takes `file://` links and paths starting with `~`. If the built game has gone missing (an antivirus), Play builds it again. The free-space check before unpacking a compressed image uses the full disc size. Linux: the menu entry hides itself once the download is moved or deleted; source builds respect memory limits in older (cgroup v1) containers.
- Android: a disc copy cut short (a cloud drive) is reported with advice instead of failing later as damaged; the APK is attached to its release even when the Mac download builds slowly, and the release notes list every image type the app reads.
- Android: copying a game image can now be cancelled. The partial copy is deleted and the image you had stays.
- Android: a full phone, a file Android no longer lets the app read, or a file moved since you picked it are now explained plainly instead of showing system error text. A full phone during the build is said the same way.
- Android: saving the troubleshooting log over an existing file no longer leaves old text at its end.
- Updates check there is room on the drive before downloading, instead of failing partway with a cryptic unpacking error.
- Linux/macOS: builds no longer fail every tool with "exit code 255" when the launcher was started from a program that ignores child signals.
- RecompLauncher: closing RecompLauncher during setup now stops the setup and its compilers, which on macOS used to keep running.
- billy.sh rebuilds after an uncommitted change to the source before starting the game.

## [0.5.4] - 2026-12-21

- Expand GameCube disc support and graphics controls.
- Improve the memory use of sanitizer builds.
- Redact local profile paths in crash reports and GPU captures.

## [0.5.3] - 2026-12-20

- Show the startup message before the game renderer and audio initialise. Keep showing it until Vulkan accepts a game picture, including when the first presentation is skipped.
- Log the SDL video backend, renderer and audio startup stages, and the first accepted game picture to help diagnose black screens.

## [0.5.2] - 2026-12-18

- Start with defaults when the settings directory cannot be created because a file already occupies its path. The memory card regression test now checks the contents of the retained save.

## [0.5.1] - 2026-12-18

### Fixed

- Android: Back (the edge swipe or the navigation bar's button) opens the settings menu, which has Quit the game, as it was meant to: SDL's view took it first as a key of its own, so the menu never opened. A controller's Back stays the game's button.
- The disc reader no longer leaves a cut-short `main.dol` or a half-made extraction behind when a copy fails (a damaged image, a full drive): `qilin-disc dol` and `extract` remove what they wrote.
- Windows: a disc image that another program also has open (a download manager, a sync client) is read, rather than refused as damaged.
- GCZ images whose last block was compressed whole, padding included, are read.
- The disc check says when a file is empty, holds only zeros where a disc starts, or is a CISO cut short: an unfinished copy or download, to copy again (it said "This isn't a GameCube disc image").
- Windows: a crash through `abort()` (a failed check, a pure virtual call) or a bad argument to the C runtime is written to `billy.log` as a crash report, rather than the game closing without a word.
- The recompiler tools give clearer errors: `qilin` won't write a listing over its input `main.dol`, `--build` without a title and plan rows with bad addresses are named, `qilin-dsp` no longer crashes on an output folder it can't make, and `--help` works for `qilin` and `qilin-disc`.
- Source build on Windows: the disc picker shows `.gcz`, `.rvz` and `.wia` images, and a folder or a missing file given as the disc is said plainly. Visual Studio 2026 works for the Visual Studio compiler's build, and an installation without the C++ tools isn't picked.
- `Update Billy Hatcher.bat` builds the launcher again too, so Play Billy Hatcher opens the updated one.
- `./billy.sh` and `Play Billy Hatcher.bat -Play` build the game again first when the checkout has changed since it was built (a `git pull` by hand), instead of starting the old one.
- `billy.sh`: a missing `make` says what to install; a folder given as `--disc` is said plainly; `CXX=c++` gets `cc` as its C compiler.
- Source launcher: Check for updates on a tag, a commit, or a branch without an upstream says what to do, instead of git's error.
- Android (experimental): a European or Japanese disc is lifted with its own plan on the phone; a refused disc image says why, in identify's words; an interrupted copy no longer leaves a disc-sized file behind, and a second copy can't start while one runs.
- `check-controls.ps1`: relative paths work for `-Summarise`, `-Disc` and `-Game`.
- The downloads' READMEs say what a Switch or PlayStation controller's buttons are, and that the build lifts with the kit's `plans` folder.
- **When a save can't be written** (a full disk, the file held by another program, `save-backups` not writable), the game says why on screen, not only in `billy.log`.
- Save files named in capitals (`SAVE.GCI`) are found on the memory card. A `.gcs` or `.sav` in the card folder is named in the log with how to convert it, and a `.gci` left off the card says why.
- A save restore (`restore-save.txt`) that can't be carried out no longer stops the game: the saves stay as they were and a note says so.
- A `billy.ini` that is a folder or can't be read is said, with the reason and what to do.
- `billyhatcher --help` and `--version` work; an unknown option, two discs, or `--headless` with `--offscreen` gets a clear message instead of "disc not found".
- `BILLY_AUDIO_DUMP`: the WAV file holds the whole recording (up to the last 5 s were cut off).
- Developer variables are sturdier: spaces and trailing commas are taken in `BILLY_INPUT` and `BILLY_WATCH`; bad `BILLY_THREADS`, `BILLY_DSP_CAPTURE_AT` and `BILLY_SCALE` values are reported rather than misread; `BILLY_PROFILE` on macOS no longer stops the game.
- A controller that refuses rumble is no longer asked again every frame, and rumble always stops when it should.
- Starting the game minimised no longer breaks the settings menu.
- The graphics driver's device and format lists are read reliably, a window surface lost meanwhile is made again, and a window with no usable pixel format gets a clear message. If the chosen GPU is present but can't run the game, the log says why; Vulkan errors such as `VK_ERROR_UNKNOWN` are named.
- The shader cache is no longer cut short or overwritten when the driver's cache grows while it is saved.
- The F3 frame times and the performance reports no longer count pictures while the window is minimised or hidden, and a desktop whose refresh rate the system doesn't report no longer switches the display mode in full screen.
- A long F9 capture that runs out of memory leaves out the pictures that don't fit instead of crashing.
- Windows: exclusive-mode sound no longer uses a whole CPU core when the device's wait fails.
- Android (experimental): the PC's Android builder, `build-apk.py` and `android_setup.py` take `.gcz`, `.rvz` and `.wia` images as the app does, and a disc check that gives no answer is a plain message. The app checks the phone's free space before copying the image, shows "N of M MB copied", keeps the screen on while it copies and builds, and a build survives the launcher being re-created (rotating, a font or language change). Back opens the settings menu instead of closing the game; the game's reset reopens it; the PC-built APK runs the game in its own process. A thumb resting on the screen beside the controls no longer leaves the touch buttons dead. The game's log also goes to logcat. The in-app help and `README.txt` start with the APK and list every image type.
- `billy.ini` saved by Notepad as "Unicode" (UTF-16) or with old Mac line ends is read, rather than every line failing; values written with the menu's units (`80%`, `4x`, `40 ms`) are taken.
- Controllers: a button pressed and let go between two reads of the pad (a quick tap) and a trigger squeezed briefly are seen by the game.
- The render scale is lowered to the largest the GPU can make (Raspberry Pi 4, many phones), and said once in the log, rather than asking it for a picture larger than it can make. FSR 3's setup is undone whole when part of it fails.
- Saving is waited for by time (10 s), not by a count of polls that could end before a slow save finished; the same for the reset's wait.
- Linux and macOS: a pipe or device given as the disc is refused with a message, rather than the game waiting for ever; a disc in a folder that can't be opened says so rather than "moved or deleted".
- A developer or tuning variable (`BILLY_*`, `QILIN_*`) with a value that isn't a number is said in the log rather than silently ignored; `BILLY_INTERP_LOG`, `BILLY_SURVEY` and `BILLY_PROBE_DIR` take folders with any letters; `render_test` refuses a count of 0; `--offscreen` draws at the size of the pictures it saves (2x), not 3x.
- Windows: a game started without `LOCALAPPDATA` in its environment uses the profile's `AppData\Local` rather than stopping; the last copy's lock still being deleted (a virus scanner) is waited for rather than the game running unlocked.
- When the game stands still for 10 s, the log names the last file it opened, what the main loop was doing, and each game thread's wait and the drive's state.
- The iPad README lists every image type the game reads.

## [0.5.0] - 2026-12-17

- The Windows download no longer carries `Check controls and performance.bat` and `kit\check-controls.ps1`: the maintainer's hardware checklist, which players didn't need and which could draw antivirus or SmartScreen prompts. It stays in the project for the maintainer, as APB QilinRecomp's.

### Fixed

- Tests no longer fail only because other builds are loading the computer: the guest clock's four-reader test waits with atomic wait/notify instead of spinning with yields (10 to 80 s under load, past its 30 s limit; now about 1 s); the thread model's safe-point checks loop until the alarm's thread has run (up to 30 s) instead of a fixed 100 ms; the thread tests' limit is 300 s (0.3 s idle, 107 s measured with every core busy).
- **The game starts in about a second instead of a black window for 30 to 100 s.** The SDK's audio set-up (`AIInit`) times the audio sample counter's next step after a change of rate and tries again until the step lands within a few microseconds of where the console puts it. The wait for that step slept up to a millisecond, so every try came out wrong and it kept trying for half a minute on an idle PC (97 s on a busy one) before the game drew anything. A loop reading the counter now wakes at its next step. Measured offscreen from the disc image: the first file loaded after 32 s before, 0.9 to 1.2 s now.
- **Until the game's first picture the window shows "Starting Billy Hatcher..." with the seconds so far**, rather than staying black (with a note after 10 s that a busy PC makes it slower). The settings hint's ten seconds now count from the first picture, when it can be seen.
- **Windows: `billy.lock` is no longer left in the data folder after the game closes.** The lock that keeps a second copy of the game off the same folder is now deleted when it is let go, by the game or by Windows at the process's end, however it ends; it still works the same while the game runs.
- GCZ, WIA and RVZ disc images are read directly, by the game, the launcher and `qilin-disc`: no converting to ISO first. WIA (LZMA, LZMA2, purge or uncompressed) and RVZ (Zstandard, LZMA or LZMA2) are read; only a `.wia` compressed with bzip2 is refused, with how to convert it to RVZ in Dolphin. Every byte read was checked against the ISO for each format, and the game was built and run from an `.rvz`. `qilin identify` names a GCZ, WIA or RVZ image's game, disc ID and revision as it does an ISO's. The decompressors come from libchdr (BSD-3-Clause); their licences are in the download's `LICENSES/libchdr`.
- The launcher says plainly which discs work and what they need: an unsupported disc image or file is named with its game, disc ID, region, revision and format before anything is unpacked or built, a wrong file type says which types this download reads, and the identify answer for an unchanged file is kept, so a restart doesn't check the disc again.
- The README has a "Your disc" section near the top: the exact release, disc ID and revision, the file types and what each needs, how to dump your own disc, and how a dump is checked.
- **Settings changed in the menu are kept when the game is quit from the menu, or the window closed with it open**: only Close saved them.
- **A settings file that can't be written (a full disk, the file held by a sync client or a virus scanner) is said on screen**, not only in `billy.log`, so the player knows the menu's changes last only until the game closes.
- Android: after each rotation, resize or return to the app the swapchain is no longer rebuilt three more times (each with a wait for the GPU, a visible hitch): with the identity pre-transform Android calls every frame suboptimal, which is what is wanted.
- **"Quit the game" in the settings menu asks first** ("Keep playing" is focused; Esc or the controller's cancel button keeps playing). It sits beside Close, where a controller press or a slip of the mouse lands, and quit at once, losing what the game hadn't saved.
- **A sound device chosen in the settings and then unplugged (a USB or Bluetooth headset) no longer leaves the game silent.** SDL keeps such a device's stream running on a stand-in that throws the sound away, so the check for a device that stopped asking for sound never saw it go; the game now hears SDL's "device removed" and moves to the system's default.
- **Quitting while the game is saving no longer loses the save.** Closing the window, or Quit in the settings menu, during "Saving..." used to end the program before the memory card write was committed (it is committed when the card's time is up, and the game stands still while the menu is open). The game now runs on, the menu closed, until the card has been quiet for half a second (five seconds at most), then closes.
- **A picture the game made from the screen (an EFB copy) and shows again after ten seconds or more no longer comes back blank.** Such a copy exists only on the GPU and can't be made again from memory, so it is now kept until the game writes over its memory, as Dolphin does, instead of being dropped after 600 unused frames (as Wii Sports QilinRecomp's).
- **Mipmapped textures are drawn at the console's level of detail.** The game's texture LOD bias was applied twice, once by the sampler and again in the pixel shader, so a texture with mip levels was drawn at double its bias. The player's own LOD bias setting is unchanged.
- **Models that take their matrix from the transform unit's registers are drawn with the right matrix.** A write to XF's matrix-index registers (0x1018, 0x1019) now also sets the command processor's copy, as on the console, so vertices without their own indices no longer use a stale matrix.
- **Resetting while the game is saving no longer loses the save.** The reset now lets a memory card write that is under way finish first, as the console's own card code does.
- **A failed save restore (the save held open by another program) no longer costs a backup.** Its copy of the current save is taken back out and nothing is pruned. Saving an unchanged game no longer adds identical copies that push older backups out.
- **Escape with one of the settings menu's lists open closes the list**, not the whole menu.
- **The settings menu no longer says MSAA replaces AMD FSR 3 when FSR 3 is in fact on.** At frame rate 60, or "display" on a 60 Hz screen, FSR 3 is in effect, and only pictures between frames turn it off. The menu and the comment in `billy.ini` now say so. FSR 3's modes are also offered as soon as Render resolution is raised, without closing and reopening the menu.
- **Frame pacing on displays above about 166 Hz:** the vblank target no longer depends on undefined behaviour (a clamp whose floor was above its ceiling).
- **The previous run's log is no longer emptied when it can't be renamed to `billy.old.log`** (held open by a viewer or a virus scanner): the new run's log is added after it. A log that can't be opened now says why.
- **Linux: a relative `XDG_DATA_HOME` is ignored**, as the XDG spec and the launcher already do, so saves no longer move with the folder the game was started from.
- **macOS and Linux: a save's sync interrupted by a signal is tried again** instead of failing the save.
- **No crash at start-up when the PC's clock can't be converted to a local time**: the console's clock then starts at 2000.
- **A disc path that exists but can't be read (no permission, a drive that doesn't answer) is reported as such**, not as "no such file or folder".
- **Windows: a disc image on a network share builds and plays.** The build script resolved its path to PowerShell's `Microsoft.PowerShell.Core\FileSystem::\\server\...` form, which broke the build.
- **Windows: a build folder made with an older LLVM-MinGW is configured and compiled again** when the pinned version changes. Before, the new compiler was downloaded and named in the output, but the old one was still used.
- Windows: each guest thread that ended no longer leaks a timer handle.
- `Check controls and performance`: the performance table's fps, 1% low and worst-frame columns are filled for every report, not only the first.
- Android (experimental): on a rotated screen the swapchain is the window's way round, so the picture isn't squeezed.
- The launcher: a build that fails because the drive filled up says so, naming the drive and its free space (it said only "failed (exit code 1)", with "No space left on device" in build.log), and its text wraps only between words (a file type such as `.wbfs` was split as "(." and "wbfs").

### Changed

- **Groundwork for the European (GEZP8P) and Japanese (GEZJ8P) releases.** Every place in the game's code or data the lifter and the runtime name (about 200 addresses in 21 files) now comes from one description per build, by the decomp's names (`recomp/src/builds.*`), checked against the build's own code (`verify_build`); the natives are placed after `main.dol` has chosen its build. A release without a map is found by shape: `qilin sdk` matches the functions of GEZE8P's table by their masked bytes (`recomp/src/sdk_match.*`, fingerprints made from GEZE8P's own `main.dol` with `qilin fingerprints`) and names whatever it can't find. The console follows the build: PAL's 50 Hz and EuRGB60 (`pal60` in `billy.ini`), the European disc's five languages, a Japanese console's font encoding. A memory card save of another region of the game is the game's own, so one save serves every release. GEZE8P's lift is byte-identical (docs/design.md, "Builds and regions").
- **The European and Japanese discs are taken.** `qilin identify` takes a GEZP8P or GEZJ8P revision 0 image when every place the port needs is found in its `main.dol` by shape (exit 0, with the new `"checked": false`, its SHA-256 to report), refuses one with places missing by their names, and names an unknown release's `main.dol` by its SHA-256; `--build` also takes those releases' titles. The downloads lift with `--plans {kit}/plans` (`kit/plans/GEZE8P/plan.tsv`, moved by shape to another release), the source build with `--plans data`, the Android app likewise; the launcher manifest, the player and Android READMEs and the README's "Your disc" (supported and other releases, shared saves, the European console settings) say so.
- **`billy.sh` on macOS runs as many compiles at once as the memory allows** (one per 1.5 GB), as it already did on Linux, rather than one per core, which made an 8 GB Mac swap. A remembered disc that has moved now gets a message saying so and how to choose it again.
- Android: every release now has an APK (`-android.apk`) that builds the game on the phone from your own disc image, with no PC needed. It's signed with the same key every release, so updates install over it; the earlier on-device preview APK must be uninstalled first. The game is now linked without OpenGL ES (it draws with Vulkan), which the phone's build was missing and couldn't finish without. CI builds the APK and runs its on-device toolchain in an Android emulator before each release.

## [0.4.8] - 2026-12-16

### Changed

- **The build's version and platform are now the first line of every log and crash report**, and come before command-line errors and the 'already running' message.
- **Clearer errors.** The wrong disc and a modified `main.dol` say what to do, a failed reset says why and what to do, `billy.sh` stops early with a clear message when the compiler is too old for C++23, and the DVD log notes a read that recovered on retry.

### Fixed

- **A Switch Pro controller's or Joy-Cons' A, B, X and Y are the GameCube's buttons of the same letter.** SDL3 names a controller's buttons by position only, and the defaults put the GameCube's buttons by position on an Xbox pad, so a Switch controller's B (bottom) was A, Y (left) was B, A (right) was X and X (top) was Y. The host now reads the letters SDL says are printed on each controller (`SDL_GetGamepadButtonLabel`, again when the controller is remapped) and, on a controller with Nintendo's letters elsewhere than an Xbox pad's, takes each lettered button as the GameCube's button of that letter (`face_buttons` in `host/include/qilin/host/pad.hpp`). Xbox and PlayStation controllers, and GameCube controllers on an adapter (whose letters already sit where the defaults put them), are unchanged. `billy.ini` keeps its names (an Xbox pad's) and isn't changed: a Switch controller's B shows as pad X, its X as pad B. Anyone who swapped A, B, X or Y by hand in `billy.ini` or the Controls page for a Switch controller should set them back (Controls page: back to the defaults).
- **A memory-card folder that can't be listed no longer makes every save disappear**, and one unreadable entry no longer ends the listing.
- **A disc or checkout in a folder with brackets in its name (such as `Billy [GC]`) is found**, so Play works.
- **Windows: a disc image or extracted folder at a path over 260 characters opens.**
- **An extracted-folder disc opened with a relative path keeps working** after the working folder changes.
- **Disc extraction refuses entries named after Windows devices** (NUL, CON, COM1, LPT1...), no longer silently overwrites files whose names differ only by case, and notices a target folder that already exists or is in use.

## [0.4.7] - 2026-12-15

- Format file timestamps portably in the Windows launcher and iOS transfers.
- Keep DVD transfer counts in sync with file opens and reads.

### Added

- **AMD FSR 3** (FidelityFX Super Resolution 3.1.6, from AMD's FidelityFX SDK v2.4.0, MIT): temporal anti-aliasing and upscaling of the 3D scene, before the effects that copy the EFB and the HUD (`fsr3 = native | quality | balanced | performance` and the settings menu's AMD FSR 3 list; off by default), and frame generation (`fsr3_frame_generation = on`: a frame made between each two, for a display of 120 Hz). A mode is offered only where the scene it is given has twice the console's resolution or more: render resolution 2x for native, 3x for quality, 4x for balanced and performance; below that the menu greys it and says how far to raise the render resolution, and MSAA is used. FSR 3 takes MSAA's place and works at the game's own frame rate. The projection comes from GX's projection registers; the motion vectors from the position matrices, which hold the camera's view: each draw of the scene that writes depth is drawn again with this frame's matrices and last frame's, paired as for the pictures between frames (`billyhatcher/src/fsr3/`, docs/design.md, "FSR 3"). The shaders are AMD's HLSL compiled once with DXC by `tools/fsr3_sdk.py`; the `.inc` files are committed.
- **An experimental Android kit, ARM64** (from Mario Kart: Double Dash!! QilinRecomp's): Android 13 or newer with a Vulkan 1.3 driver. The game's runtime cross-compiled with the Android NDK (`tools/player-kit/android.cmake`, `libbilly_android_kit.a`) and an app around it (`tools/player-kit/android`: a launcher that copies in the player's disc image, SDL's activity for the game), from which `build-apk.py` builds a personal APK with the code lifted from the player's own disc (main.dol, the movie module and the DSP microcode, as the desktop kit's steps). On Windows, `Set up Billy Hatcher for Android.exe` (`tools/player-kit/android-builder`) does it all: it checks the disc, installs Python, Java and the Android build tools from their official sources (pinned and checked), builds the APK and saves it or installs it by USB. `.github/workflows/player-kit-android.yml` builds both downloads (`-android-arm64.zip`, `-android-setup-windows-x64.zip`), links the runtime as the APK does, assembles an APK from synthetic tables, and attaches them to a release; neither holds anything made from the game.
- Android's touch controls, for a 3D platformer: the GameCube controller as the desktop game maps it, the stick at the bottom left, A with B, X and Y around it at the bottom right and Z above them, L and R at the sides, Start at the top, and a drag anywhere else on the right half for the C-stick (the camera); several fingers at once, and off in the launcher for a controller. A Settings button opens the settings menu, which works by touch. The touch controls reach the first port at `PADRead`, with a controller's input, and give the game nothing while the menu is up or until they are let go after it (`billyhatcher/src/android_touch.cpp`, `touch.hpp`; `billyhatcher_touch_test`; the layout's own test, `tools/tests/android/TouchLayoutTest.java`, runs where there is a JDK). On Android the data folder is the app's own, the game runs on a 16 MB stack of its own, the app in the background parks the game as on iPadOS, and the game's reset closes the app.

### Changed

- **A retrace while the main thread waits for a frame is shown at once** (as Punch-Out!! Wii QilinRecomp's, `next_frame_us`'s stop test and `wake_frame_waiter`): VI's retrace wakes the main thread, which showed that picture only when a frame came or its wait ran out (up to 4 ms). From the retrace to the picture being taken, offscreen into stage 1, side by side with the wake turned off: a median of 0.3-2.1 ms before and 0.008 ms now, a mean of 0.9-2.3 ms before and 0.01-0.05 ms now; 10-600 retraces in 600 over 1 ms before (half of them in stage 1), 0-3 now.
- **Three frames in flight on the GPU instead of two** (as Punch-Out!! Wii QilinRecomp's renderer; `BILLY_GPU_SLOTS=2` for two): a frame the GPU took longer over than usual had the main thread wait for it before recording the next. Offscreen in stage 1 at 8x with 8x MSAA and SMAA (alternated runs, the development PC's GPU shared with other programs): 279 and 289 frames shown in 300 retraces with three, against 180 and 272 with two; the main thread waited 0.1-3.7 ms a frame for the GPU against 12.5-25 ms. At 60 frames a second with the GPU keeping up, the third is never filled.

## [0.4.2] - 2026-12-14

- Keep guest clock readings consistent across pauses
- Handle long Windows launcher input and tool paths
- Fix Windows launcher reopening player kit files
- Reject ambiguous native paths in cache and capture I/O

## [0.4.0] - 2026-12-10

### Added

- HUD placement: Custom moves the HUD in from the screen's edges, its parts at the sides by a horizontal inset and those also at the top or bottom by a vertical one (0-25% of the picture each; `hud_placement`, `hud_inset_x`, `hud_inset_y` in `[display]`), as Simpsons Road Rage QilinRecomp has it. In play, at 4:3 and on wider pictures; the middle, menus and movies stay as the game lays them out.
- Controllers: a `gamecontrollerdb.txt` next to the program gives SDL layouts for pads it doesn't know (`SDL_GAMECONTROLLERCONFIG_FILE` still wins).
- `BILLY_PROFILE` on Windows: a sampling profiler (1 kHz of each thread's CPU time, `BILLY_PROFILE_WALL=1` for waits too), named from the PDB that `-DQILIN_PROFILE_SYMBOLS=ON` gives by `tools/analysis/profile_report.py`.
- The log starts with the game and its version, and a fatal error's or crash's report names the build.

### Fixed

- **The analogue triggers read at eight bits, as on a GameCube**: the game's controller code is left in the SDK's default analogue mode 3 (its `AnalogMode` holds 0x300 and Billy Hatcher never changes it), which reports L and R with eight bits. The triggers were cut to four bits, as in mode 0, so a half press moved in 16 steps instead of 256.
- **A sound error no longer ends the game** (as Punch-Out!! QilinRecomp's host): SDL failing on a running stream (the callback queuing samples, a change of rate, speed or volume) stopped the game with a fatal error. The device now counts as lost, the sound goes nowhere meanwhile, and `keep_playing` opens a device again on its next look, within half a second.
- **Guest memory on 16 KB pages** (from Mario Kart: Double Dash QilinRecomp): the ranges made usable are aligned to the system's page size, not 4 KB, as `mprotect` needs on Apple silicon and some Android devices.
- **iPadOS and iOS: a Vulkan failure before the game's own fatal path is set is shown** (from Punch-Out!! QilinRecomp), not left to an app's stderr, which nobody sees.
- `Play Billy Hatcher.bat`'s launcher (the one built from the source) links again with launcher 16: it checks the disc through the launcher's own check, with this build's `qilin` copied into its `kit` folder as a download has it, instead of its own copy of that check.
- With MSAA on, dots of the wrong colour along texture seams: multisampled draws interpolate their colours and texture coordinates at the centroid (a SPIR-V decoration added as the shader modules are made), so a pixel whose centre is just past a triangle's edge is no longer shaded from values carried past it (as Mario Kart: Double Dash QilinRecomp does). With MSAA off the shaders are exactly as before. `billyhatcher_render_test` checks a texture seam (196 wrong pixels at 4x without the fix, none with).
- At a render resolution above 1x the frame buffer copy's deflicker filter keeps to the line itself instead of blurring across several rows of the sharper picture (as Wii Sports QilinRecomp does); effect copies with other weights and texture copies keep theirs.
- Function discovery: a pointer to a function built from a register set before a loop (CodeWarrior hoists the `lis` out of the loop that uses it) is followed, as in Wii Sports QilinRecomp. Billy Hatcher's own disc finds the same functions as before.
- SDK behaviour checked against the game's own code: `DVDCancelAsync` calls back at once unless a read is in flight, whose cancel ends when the drive stops; the next DVD read starts after the finished read's callback; `SIGetTypeAsync` answers from the SDK's type cache; `EXIGetID` stops for devices 1 and 2 on channels 1 and 2; a card call refused before the control block is taken keeps the result code; alarms due together fire in their times' order; with the scheduler off, a thread that sleeps or suspends itself runs on; the pixel engine's token and draw-done interrupts are one per acknowledgement.
- GX: vertex colours in formats 6 and 7 are four bytes for the decoder as for the recorder; a fractional maximum LOD keeps the mip level above it; an EFB copy is checked against all the memory under it; a copy's partial clear stays inside the EFB and sets its own topology; the EFB's depth can be cleared whole; a CPU copy with no pixel copies nothing; a draw whose viewport the device can't take is skipped; frC's 25-bit rounding leaves a NaN or an infinity as it is.
- Textures: the cache is bounded in count and size, not only in time (a palette changed every frame no longer fills memory). Texture packs: a picture too large is refused by its PNG header before it is decoded, and a replacement larger than the GPU's textures is halved to fit.
- Renderer: saved pipelines are only used on the device and driver that made them; pipelines that can't be saved (a read-only or full data folder) are said once and not retried.
- Display: a window whose images stop coming costs the wait once, not each picture; presents are fenced where the driver can; the swapchain keeps within the surface's limits; a surface lost while the swapchain is rebuilt is made again; a window with no height isn't drawn into and the picture is never placed at zero size; two monitors of one model can each be chosen; on a display without 8-bit UNORM the window's format is never an sRGB-encoding one.
- Sound: a volume change or the background mute fades over 10 ms instead of clicking; exclusive mode follows Windows' mute and volume on a device with its own volume, sets up the queue before its feed is installed, and falls back to sharing when its stream can't be fed; the queue follows the device's period after SDL moves the stream to a new default; a device slow to start again after a pause isn't taken for unplugged; a device found after none is logged as connected.
- Saves: a full host disk is a full card, not an I/O error; the rename that swaps in a new file reaches the disk too, and on macOS and iOS saves are synced to the drive itself (`F_FULLFSYNC`); a replacement held for a moment by another program (a virus scanner, the indexer, a sync client) is tried again for up to a second, for saves, settings and cache files.
- Save history: a read-only save is kept, not refused; an old copy that can't be removed, or one cut short under the next backup's name, doesn't refuse the save; copies cut short are removed at the start; a copy made with the clock set back isn't pruned at once; a restore request is on the disk before the game restarts.
- Reset: the old run's log is kept (it was emptied), files the game opened aren't kept open across it on Linux and macOS, and the save restore waits once instead of up to 26 s.
- Menu and settings: keys are shown as the keyboard's layout labels them; the comma and the keypad's comma can be bound; a controller plugged in while the menu is closed works the menu; the menu follows the display's scale when the window moves and the window's pixel format; Close and Quit get a line of their own in a narrow window; a frame rate of my own left at 60 is the file's 60.
- Controllers: identical controllers keep their places when plugged in again.
- The log stops taking lines at 64 MiB, but for a crash or fatal error. `BILLY_AUDIO_DUMP` takes any file name and says when a dump can't go on. A capture that fails to be written isn't left half made, and a second one within the same second doesn't replace the first. On iOS a fatal error points to the log only where there is one.
- Tests and CI: the host layer's own tests are built and run again; the crash handler's report is tested; the native SDK memory paths are checked against step-by-step models of the routines; the lifter's difftest runs four times the encodings and the sequence test 1000 more programs, mostly floating-point and `psq_l`/`psq_st`; `render_test` passes multisampled; temporary files are named for the run; the GCC, sanitizer and ThreadSanitizer builds pass.
- Recompiler (from Wii Sports QilinRecomp): two switches sharing one loop are proven, and a switch's bound check is looked for further back (38 instructions).

### Changed

- Launcher 16 (`tools/player-kit/launcher/`): the same launcher folder as every sister project, the union of their copies (Toy Commander's several games per download, Wii Play's Dolphin disc images, Road Rage's image extraction, shader preparation, disc library scan and crash report, Metropolis Street Racer's bounded file reads and safer program swaps, and the shared JSON, version and command parser tests). Each game-specific feature is a `game.txt` key, off by default, so nothing changes for this game's players beyond the shared fixes; ADOPTING.md lists the keys.
- docs/design.md no longer says the picture is 4:3 and the frame rate the game's own: both enhancements work in play.

### Performance

- **Performance**: on Windows a game started at normal priority runs at above-normal priority (as Grabbed by the Ghoulies and Wii Play QilinRecomp do), so a busy machine's other programs (a build, say) don't take the processor from the game's threads that the multimedia scheduler doesn't lift; the shader compiles and cache saves drop to the lowest level, at most level with other programs' ordinary threads. A game started lower on purpose stays there; `BILLY_PRIORITY=normal` keeps it normal.
- **Performance**: GX RGB565 and RGB5A3 texture decoding uses vector rows for full tiles on x86-64.
- **Performance**: GX CMPR decompression blends packed colours and writes pixel rows in blocks.
- **Performance**: skip GX texture-cache sweeps until an idle entry can expire.
- **Performance**: GX C4 and C8 textures expand the palette once before decoding large mip levels.
- **Performance**: full GX RGBA8 texture tiles interleave their colour planes in vector rows on x86-64 and AArch64.
- **Performance**: verified SDK routines now use native host memory operations in cached guest RAM (`memcpy`, `__fill_mem`, `strlen`, `strncmp`). Transfers that need the original interrupt or hardware behaviour use the lifted routines.
- **Performance**: paired singles in vector registers. A single-mode function with paired-single work keeps each FPR as one vector (`ps::V`: SSE2/SSE4.1/FMA, NEON or plain pairs), bit for bit the scalar helpers' results, `psq_l`/`psq_st` of the integer types included. The movie decoder's colour conversion, the hottest paired function, runs in 6.6 kcycles a call instead of 16.1 (5800X); `qilin lift --no-ps-vectors` lifts as before.
- **Performance**: input is read with one look at the keyboard a pass and controllers found without copies (the four ports' mapping 749 to 390 ns a pass).

## [0.3.4] - 2026-12-08

### Fixed

- Keep compiler cache entries separate when source paths, compiler arguments, or environment overrides differ.
- Preserve complete launcher records during concurrent writes. Keep both streams when child output and errors share a log.
- Validate update names and sizes, honor cancellation before unpacking, and preserve files when a new launcher name is already in use.

## [0.3.3] - 2026-12-07

- The saver stays alive until shader compiler workers finish, so its final snapshot includes their results.

- Pipeline cache persistence uses Road Rage's checked, synced, unique temporary replacement. Failed writes remain pending for retry without losing concurrent pipeline additions. Shader-key batches are replaced whole so a short write cannot corrupt their journal.

### Changed

- Updated the project code and documentation notices to all rights reserved.

## [0.3.2] - 2026-12-04

- **Fixed** (wider pictures): the rest of what still kept to the 4:3 view at 16:9, 21:9 and wider, found by reading every place the game uses a camera's field of view or the frame's width beside a point it takes into view. An enemy's life bar faded out while its enemy stood at a side past the 4:3 middle, and one near a side stood at the 4:3 edge, off its enemy: its placing (8004C128) tests and places it against the camera's tangent and aspect and the render mode's frame width, and while the picture is wider it now sees all three widened alike, so the bar shows over its enemy anywhere in the picture, keeps inside the wider picture's edges and is placed at the same pixels a unit as before. Rooms seen only through a doorway at a side were left out: the frustum the stage's doorways are tested against (8004FEA8) is built from the camera's aspect, now widened. Effects that read the copy of the frame behind them, with texture coordinates from where each vertex is drawn (C_MTXLightPerspective with a camera's field of view and aspect, nine calls), read it further out from the middle by as much as the picture is widened; their aspect is now widened too. The lock-on cursor, drawn as the game's 2D at the 4:3 picture's pixels, was pulled towards a side with the HUD at the edges, and stood off its target with the HUD stretched: its matrix loads now carry the follows-the-scene context (`mtxtag.cpp`), and the HUD's placing squeezes such parts about the middle, onto what they mark, whatever the HUD's place (`hud.cpp`). Four `wrap` rows in the plan; 4:3 is as before. `billyhatcher_enhance_test` checks the wrappers and the placing, `billyhatcher_render_test` the cursor's context and where a mark is drawn.

## [0.3.1] - 2026-12-04

- **Fixed** (wider pictures): at 16:9, 21:9 and wider, things at the sides past the 4:3 middle weren't drawn: the stage's objects, enemies, eggs, fruit and effects appeared only once they came into the 4:3 view. The game asks its cameras' visibility test (800070E0, from 107 places) whether each is in sight, against the camera's own 4:3 field of view (its tangent at +0x48 and aspect at +0x4C); while the picture is wider, that test now sees the field across widened as much as the picture, and up and down as it was, and the camera's own numbers are put back as it returns (`enhance.cpp`, a `wrap` in the plan). 4:3 is as before; `billyhatcher_enhance_test` checks both.

## [0.3.0] - 2026-12-04

- **The players' launcher is launcher 6** (copied from Toy Commander's): Play on iPad builds an app that asks for entitlements again without them when a free team can't sign them, and says what that may cost; this game's iPad app asks for none, so nothing changes for it.

- Multisampling smooths cut-outs' edges too (leaves, grass, fences, outlined text: draws whose alpha test can drop pixels): the test is made for each sample, each with the pixel's alpha moved along its slope to the sample's place, so the TEV still runs once a pixel (`gx.frag`'s COVERAGE modules, chosen only with `msaa` above off; no device feature needed). Off draws exactly as before. At 4x on a GTX 1080 Ti the GPU's time rises a tenth to a fifth on the title and stage 1 (title at 2x resolution 0.62 to 0.75 ms, stage 0.56 to 0.62 ms).

- **Reload texture pack** on the menu's Display page (beside Load texture packs, as Toy Commander QilinRecomp's): `textures/load` read again while the game runs; files added, edited (their time or size changed) or removed are drawn as they now are once the menu closes, and the textures whose files didn't change are not made again. `billyhatcher_pack_test` checks all three.

- **Fixed**: changing the anisotropic filtering or the texture LOD bias while pictures between frames were being drawn destroyed samplers and texture sets the held frame's recorded draws still bound; and going back to pictures between frames (the frame rate changed, the display's rate crossed 60) blended one picture from a frame any number of frames old. The frames held are now let go first (`Renderer::discard_held`, as Mario Kart: Double Dash!! QilinRecomp 0.1.1's); `billyhatcher_render_test` holds both.

- **Fixed** (pictures between frames): a position matrix written in part, across two slots, or again with the same values by an untagged write kept the tag of the load its slot had before, so the draws after it moved between frames as the earlier object did. Such a write now takes the load from every slot it reaches; a whole load names it again (as Mario Kart: Double Dash!! QilinRecomp 0.1.4's; a case in `billyhatcher_enhance_test`).

- **Fixed** (sound): after a stall of 100 ms or more (pipelines compiling, a slow disc) the audio DMA neither reloaded its buffer nor raised its interrupt, so the stale buffer was played a period later and the game was asked for new sound late; the old buffer is now dropped, the next one loaded and the interrupt raised at once. And changing the AI stream's rate while its sample counter ran counted all the time before at the new rate (the counter jumped); the count is now kept. Both as Mario Kart: Double Dash!! QilinRecomp's (0.1.3, 0.1.4), with its test (`billyhatcher_audio_dma_test`).

- **Fixed** (Windows): saves, settings, the log, the pipeline cache and the save history with a Windows user name or data folder outside the system's code page (Japanese on an English Windows, say) where the UTF-8 manifest isn't in effect (Windows 10 before 1903): `LOCALAPPDATA`, `BILLY_SAVE_DIR` and `QILIN_SAVE_DIR` are read wide, files are opened through their UTF-16 names and paths are put into messages as UTF-8 (a narrow `path::string()` threw there). As Mario Kart: Double Dash!! QilinRecomp 0.2.1's; `qilin_paths_test` is new, and the card and save-history tests now run in a folder so named.

- **Fixed** (saves): two `.gci` files holding the same save (a download dropped beside the game's own) both went on the card, where opening, writing and deleting then hit one or the other by turns. The second is now left out with a line in the log, the file under the game's own name being the one kept; and a file was called "not a card file" when listing the folder before it had failed. As Mario Kart: Double Dash!! QilinRecomp 0.1.6's, with its test case.

- **Fixed** (save recovery): a restore that can't be carried out (its backup gone, a damaged request) stopped every start until `restore-save.txt` was deleted by hand; the request is now set aside as `restore-save.failed.txt`, so the next start plays the current save. The menu lists the previous saves in the computer's own time instead of UTC. As Mario Kart: Double Dash!! QilinRecomp 0.1.5's.

- **A mistake in `billy.ini` no longer stops the game** (as Mario Kart: Double Dash!! QilinRecomp 0.1.6's): the lines that read are kept, the others go back to their defaults, the file as it was is kept as `billy.ini.bad`, and what was wrong is said on screen for 20 seconds and in the log. A key name this keyboard layout doesn't have is left out of the controls with a line in the log instead of stopping the start. A setting that is refused leaves nothing behind (an `anisotropy` or `msaa` that isn't a power of two, half a list of inputs), and a monitor, GPU or sound device name that begins or ends with a tab or other white space reads back as written.

- **Fixed**: full screen switched with F11 or Alt+Enter was forgotten at the next start unless the settings menu was opened afterwards, and F3 could write back the old setting; it is now saved when it changes. "Back to the defaults" on the Controls page also takes those inputs off the console's Reset button, and the Game page's save-recovery message is its own (it used the Controls page's). As Mario Kart: Double Dash!! QilinRecomp 0.1.5's.

- **Fixed** (sound): clicks at gaps. Where the queue ran dry, started again or was trimmed, the samples jumped; just that boundary is now bridged over 2 ms (continuous sound passes through bit for bit, and nothing more is queued), and silence is fed through a gap, so the surround decoder's delay lines and SDL's resampler move on instead of giving old rear-channel sound back when new sound comes. As Mario Kart: Double Dash!! QilinRecomp 0.1.4's, in shared and exclusive mode alike; `qilin_audio_transition_test` is its test.

- **Fixed** (macOS): the game asked for the Vulkan loader's portability enumeration without looking whether it is offered; with MoltenVK's own library and no loader (the macOS download's app) that can refuse the start. Asked for only where offered, as Mario Kart: Double Dash!!, Toy Commander and Punch-Out!! QilinRecomp do. The macOS jobs build it.

- Two checks this project had dropped are back, from Punch-Out!! and Mario Kart: Double Dash!! QilinRecomp: `qilin_fp_check` (the runtime's floating-point helpers against exact rational arithmetic, 40,000 cases: rounding, the NI flush, the 25-bit rounding of a single multiply, the single multiply-add's one rounding, conversions, quantisation, and the fres/frsqrte tables with hardware results), which is the only check of the arithmetic that doesn't share the helpers it checks, and `tools/check/verify_decoder.py` (the decoder against GNU objdump over a sweep of the encoding space, run by CI). The float helpers changed since the fork (the int conversion split, `single_to_f`, the quantisation by selects) pass it unchanged.

- Builds with sanitizers (GCC and Clang), as Mario Kart: Double Dash!! QilinRecomp's: `-DQILIN_SANITIZE=address,undefined` (or `thread`) builds everything with them and stops at the first report; the game's lifted code is left out unless `QILIN_SANITIZE_LIFTED` is on. CI runs every test under AddressSanitizer, LeakSanitizer and UndefinedBehaviorSanitizer (the render test on lavapipe and without the leak check, which made it too slow to finish; `tools/check/lsan.supp` names what the graphics stack and SDL keep until exit), and the guest threads', guest clock's, disc reader's and enhancement hooks' tests under ThreadSanitizer. CMake now says when the compiler is too old (GCC 14, Clang 19, Xcode 16, Visual Studio 2022 17.10) and no longer scans the sources for C++ modules (a second pass over every lifted file with Ninja and Clang).

- CI: each job has a time limit, a newer push to a branch replaces the run before it, compiler messages become annotations on the commit (`.github/matchers/compilers.json`, as Toy Commander QilinRecomp's), and the toolchain and MoltenVK downloads are retried. The macOS download's check now tests `qilin identify`'s contract as the Linux one does.

- A PC with no sound device at start (none connected, a driver that doesn't answer) no longer stops the game: it plays without sound, and a device connected later is opened as one is after the last was unplugged. As Toy Commander QilinRecomp's. The sound output's test (SDL's dummy driver) passes as before.

- The game tells Vulkan and SDL its own name: the Vulkan application name and the host's default window title still said Mario Kart: Double Dash!! (what a driver's per-game settings and GPU tools see), and the system's sound mixer now calls it Billy Hatcher and the Giant Egg instead of SDL's default name.

- **Fixed** (pictures between frames): a model's second and later materials took their texture matrices' older values from the first material's state, so a texture could move towards another material's matrix between frames. Each state now blends from the older frame's state for the same material (the states under a paired position load, in their order, where both frames have as many and the two draw with the same images, palettes, texgens, post-transform matrices and coordinate scales); otherwise the newer frame's matrix is used as it is. As Mario Kart: Double Dash!! QilinRecomp's (0.1.2, 0.1.4), with its cases in `billyhatcher_interp_test` (new: frames made by hand, no GPU). `render_test --place-dff`, pair() then place() a frame, median ms before -> after on the four captures: nothing scrolling 0.095 -> 0.090, 0.154 -> 0.145, 0.077 -> 0.075, 0.082 -> 0.079; every texture matrix moved together (its new `together` mode) 0.115 -> 0.142, 0.176 -> 0.199, 0.094 -> 0.122, 0.100 -> 0.127; every state's moved by its own step (`scroll`: each then has matrices of its own to blend, where before a load's states shared the first's) 0.115 -> 0.425, 0.175 -> 0.457, 0.094 -> 0.384, 0.099 -> 0.401. Whether the game shows it isn't known: in the four captures the old rule blended no texture matrix wrongly either (a capture held against itself blends none).

## [0.2.1] - 2026-12-02

- **Fixed**: game code compiled for the player's own x86-64 processor with AVX (the launcher's -march=native on Windows and Linux) lost writes or crashed: a Clang bug (a vzeroupper after preserve_all) hit the rare floating-point helpers, which now use the usual calling convention there.
- **Multisample anti-aliasing**: `msaa = off, 2, 4 or 8` in `[display]` and "Anti-aliasing (MSAA)" on the Display page, at most what the GPU has, changed while the game runs; off by default, 4x in the `desktop` preset. Polygons' edges are smoothed; what the game reads back of the picture (its copies, its depth) is the samples resolved, so effects built on copies keep working. Off draws exactly as before.
- **Check controls and performance.bat** (Windows, the download and the source; as APB QilinRecomp's): the built game with the remembered disc, every button change and the controller ports and rumble logged, a checklist, and afterwards a folder under `Hardware checks` with the log, the settings, the F9 captures taken during the run, the PC's details and a summary of the five-second reports (`check-controls.ps1`, in `kit\` in the download). Nothing from the game's data and nothing uploaded.
- `Play Billy Hatcher.bat` opens the launcher when built from the source, as Wind Waker HD QilinRecomp's: the downloads' launcher with `tools/player-kit/source-launcher.cpp` in place of its kit (the build is `build-billy.ps1`'s, the disc check that build's `qilin identify`, an update a fast-forward of the checkout, after which the launcher builds itself again). `billyhatcher_launcher` (Windows, not the player kit) makes `launcher/Play Billy Hatcher.exe` in the build folder; `build-billy.ps1 -Launcher` builds and opens it, `-Clean` builds the game from scratch (the launcher's "Build again"). With arguments the .bat runs `build-billy.ps1 -Play` as before.
- Built from the source on Windows with Clang (`tools/build-billy.ps1`, as Wind Waker HD and Ridge Racer 7 QilinRecomp's): the LLVM-MinGW release the Windows download bundles, fetched once into `build-clang` and checked, with Visual Studio's Ninja; `-Compiler msvc` (or no download) keeps Visual Studio's compiler in `build-game`. Into stage 1 offscreen, three runs each way: the game's threads 1.52 ms of work a retrace against 1.80 with Visual Studio's compiler, the DSP 0.021 ms an AX frame against 0.026; the game's build 2 minutes against 11 (4 jobs). It targets x86-64's baseline: compiled with AVX (`-march=native` on an AVX2 PC), LLVM-MinGW 20261104's code fails `qilin_seqtest` (lost stores, a crash). `-Jobs` sets how many files compile at once (by default by cores and free memory).
- A texture LOD bias (`texture_lod_bias`, -2 to 2 in quarters, and a slider on the Display page) added to each mipmapped texture's own, as Wind Waker HD QilinRecomp's: below 0 sharper in the distance. 0, the default, leaves the pictures as they were.
- An interpolation delay (`interpolation_delay`, 0-100 percent of a frame, and a slider beside the frame rate): how far the pictures between frames trail the game's newest; 100, the default, is as before (all between its two newest), less shows each frame sooner and carries the pictures after it on as things were moving, as Wind Waker HD QilinRecomp's.
- A frame rate of the player's own: `frame_rate` also takes a number of pictures a second from 31 to 1000 (pictures between the game's frames at that rate, paced by the clock below the display's refresh), and the menu's Frame rate has "A number of my own" with a slider.
- Progressive scan always: the game starts in 480p without its question, B held or not; the progressive, component cable and question settings are gone (an older billy.ini's are read past).
- **Texture packs**: `texture_dump = true` saves each texture the game draws once to `textures/dump` in the data folder as `<hash>_<format>_<width>x<height>.png` (palette formats: `_<palette hash>` added, so palette swaps are textures of their own); PNG files so named in `textures/load` (or folders in it) are drawn in those textures' place, at any size, with mip levels made for them (`texture_load`, on by default). Both on the menu's Display page. Files are read and written on a thread of their own, a texture is hashed only when it is loaded and only while there is a pack or a dump, and a texture rewritten every frame (the movies) is dumped a few times only. See the README.
- One copy of the game to a data folder: a second one started on the same folder says the game is already running and closes, rather than both overwriting the saves, settings and log (`billy.lock` in the folder; the game's reset waits for it). Test runs side by side each take their own folder with `BILLY_SAVE_DIR`.
- Pictures between frames cost less: the blended states are handed to the GPU as blocks, only those blending changes made anew (a stage-1 picture wrote 5.8 MB of whole states), and the dynamic state is set only where it changes; without vsync they are presented on time to a fraction of a millisecond (a high-resolution timer on Windows, not the 1 ms tick).
- Models' vertices (position, normal, colour 0, texture coordinate 0: a stage's characters and objects) take 36 bytes instead of 60, the rest coming from the draw, as the ground's do: a stage-1 frame writes 2.8 MB to the GPU instead of 3.3 MB.
- A sound latency (`[sound] latency`, 10 to 200 ms, and a slider on the Game page, as Beat the Beat QilinComp's): how much sound is queued ahead of the device. 40, the default, is as before; less asks the device for a period short enough to keep fed with it (whole milliseconds of its rate, 2 to 10), and a setting below what the device can be fed with (twice its period and 10 ms) is raised to that and said in the log. The 5-second report now gives the device's period and how far the sound trails the game, and says every time the queue ran dry even when the game pushed nothing in those 5 s. `qilin_audio_test` checks the output on SDL's dummy driver (never heard).
- Exclusive sound on Windows (`[sound] exclusive`, off by default, and a box on the Game page, as Beat the Beat QilinComp's): the device in WASAPI's exclusive mode at its shortest period, with the same queue, latency, volume (Windows' own applied where the device doesn't) and counts as shared. Where it's refused (another program has the device, Windows' settings forbid it, no format it takes) or SDL's driver isn't WASAPI, the device is shared through SDL and the log says why. Ignored on Linux and macOS. Its format choice and fallback are unit-tested.

## [0.2.0] - 2026-12-02

- Wider pictures (Hor+) through the game's perspective setter, with its 2D (HUD, menus, movies) kept in proportion and frames without a scene shown 4:3; frame rates above the game's own by pictures made between its frames (camera and tagged matrices). The original preset forces 4:3 at the console's rate; a low-end preset for small computers.
- Native audio: the AX microcode's mixing in C++ (`host/src/dsp_ax.cpp`), bit-exact against the lifted microcode (`BILLY_AX=native|lifted|check`).
- Native GX recording: vertex decoders per layout, cached draw state, shared state blocks, 24-byte vertices for the ground, a table-driven command decoder and texture writes tracked by page protection (`BILLY_TEXTURE_WATCH=0` to turn it off).
- Every SDK function the game can reach implemented natively or proven unreachable (asynchronous memory card, rumble, controller probes, DVD cancel, ARAM free, thread priorities, the IPL font).
- The downloads for Windows, Linux x86-64 and ARM64, macOS and the iOS kit, built by CI.
- iPad and iPhone (iOS 16 or newer) through the Mac download, as Toy Commander QilinRecomp's: the Mac app carries the runtime built for iPadOS (`tools/player-kit/package-ios-kit.sh`, `ios.cmake`, the Xcode project in `ios/`), from which its launcher's Play on iPad builds the game with the player's own Apple ID. The runtime on iPadOS (`QILIN_IOS`): SDL3 for UIKit, MoltenVK linked in, the disc image from the app's Documents, the data folder and `billy.log` there, fatal errors shown, the game parked in the background, the menu in the safe area. CI builds the kit for a device and the Simulator and runs a self test in an iPad Simulator.
- Retire the boot probe. The `billyhatcher` executable, built on Mario Kart QilinRecomp's native host (`billyhatcher/src`), has replaced the hardware-level probe: `billyhatcher_boot_probe`, `qilin-vulkan`, their renderer, shaders, tests and lift plan are gone. The probe's milestones are below for the record.
- The game, from the disc in offscreen runs: the start-up prompts, the title, a save made on the memory card in slot A, New Game, the opening movie (the movie module linked wherever the game puts it) and into stage 1. EFB depth peeks answer from a frame the renderer keeps.
- Rewrite the README, `docs/design.md` and `docs/provenance.md` for the new design.
- Bring up GX register setup, write gathering, and FIFO decoding. The USA disc now requests its first 640 x 480 framebuffer copy.
- Preserve lifted stacks across the SDK's boot thread handoffs. Lift all 20 DSP dispatch entries and model DSP product registers. The USA disc now reaches GX command-processor setup.
- Advance the USA boot probe through cache synchronization, audio hardware startup, MEM1 configuration, DVD inquiry, and into the game's video and audio initialization. Port the DSP recompiler and compile the first audio program from the local USA executable.
- Lift supervisor-mode data-cache invalidation and supply boot settings through a bounded EXI SRAM read. The USA disc image now reaches a PowerPC system call.
- Handle the Video Interface clock select and Serial Interface startup requests with empty controller ports. The USA disc image now reaches data-cache invalidation.
- Model EXI channel status, empty-slot immediate transfers, and the retail Disc Interface configuration word. Booting from the USA disc image now reaches Video Interface setup.
- Handle boot-time interrupt controls for the Processor Interface, Memory Interface, DSP, and Audio Interface. Both boot paths now reach the Expansion Interface.
- Lift the performance-monitor register accesses used by startup and cover control writes, privilege checks, and counter values in the differential tests.
- Reuse Mario Kart's GameCube boot-memory layout and guest clock. Lift L2CR accesses and time-base reads so both native boot paths reach performance-monitor setup.
- Lift the FPSCR accesses used by startup. The native boot probe now reaches L2 cache setup.
- Lift MSR, HID0, and HID2 accesses used by native GameCube startup. The boot probe now reaches floating-point setup.

## [0.1.0]

- Added the C++23 GameCube disc reader, USA disc validation, PowerPC lifter, and runtime primitives.
- Added a local boot probe that compiles the lifted game code and runs the DOL entry point.
- Added a Vulkan 1.3 device and command-submission probe.
- Added disc-free core, differential, and shared launcher tests.
