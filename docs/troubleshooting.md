# Troubleshooting

What the launcher and the game say when something is wrong, and what helps. The words in quotes are the messages' own, in English; the launcher and the menu show them in your language.

The game's output is in `run.log` and `run-errors.log` and the build's in `build.log`, all in the `work` folder: in the download's folder on Windows and Linux, in `~/Library/Application Support/qilin/billy/work` on a Mac. On Android, **Save troubleshooting log** in the app collects them.

The data folder, with the saves, the settings (`billy.ini`) and the game's own log (`billy.log`), is `%LOCALAPPDATA%\qilin\billy` on Windows, `~/.local/share/qilin/billy` on Linux and `~/Library/Application Support/qilin/billy` on a Mac. **Open the data folder** in the settings (F1) opens it.

## Your disc isn't accepted

The game takes the discs named in the [README](../README.md), as an image.

| Message | What to do |
|---|---|
| "This isn't the disc image this download needs" | It is another game, region or revision: the message names it. |
| "It has been changed (patched) or damaged" | Make the image or the extracted folder again from your own disc. |
| "The image is damaged or cut short" | Copy or make the image again. |
| "can't be read to its end" | The drive was taken out or fails. Copy the image to this computer's own drive and choose it again. |
| "couldn't all be written to" | The drive is full. The message says how much room is needed. |
| "Your disc image isn't at ... any more" | Connect its drive and press **Look again**, or choose the image again where it is now. |

## The game doesn't build

| Message | What to do |
|---|---|
| "The disk is full" | Make room, or move the whole download to another drive. What was compiled is kept. **More**, **Room on the disk** can put the big files elsewhere. |
| "This computer ran out of memory" | Close other programs, then **Try again**: it goes on from the files already compiled. |
| "This download is incomplete", "A file of this download is missing" | An antivirus program may have taken a file, or the zip was opened without unpacking all of it. **More**, **Repair this download**; or unpack it again. |
| "An antivirus has probably taken it", "Another program is holding it" | The game is made on your computer, so no antivirus program has seen it before. If you trust the download, allow its folder in that program (Windows Security: Virus & threat protection, Manage settings, Exclusions), then try again. |
| "Smart App Control" | It refuses programs it doesn't know, and has no exception for a single one: it can only be turned off as a whole, and that protects the whole PC, so it is for you to decide. |
| "which can be too long for the compiler" | Move the download to a short path, such as `C:\Games`. |
| "This folder is on another computer or a network drive", or a folder that OneDrive or the like keeps in step | Move the download to a folder of this computer's own drive that isn't synchronised. |
| "This folder (...) can't be written to" | Move the download to a folder of your own. If the launcher was once started with `sudo`, make the folder your account's again. |
| "Building the game needs Apple's command line tools" (Mac) | Install them with the button there, then **Check again**. |

Anything else: **Build again from scratch** compiles everything anew. If that fails too, send `build.log`.

## The update doesn't finish

| What you see | What to do |
|---|---|
| "The download failed", "The download size differs from the published size" | Nothing was changed, and the version you have still plays. Try again, or get the new version from the release's page and unpack it over the folder (on a Mac, drag the app onto Applications and click Replace). |
| "Can't move the kit folder aside" | A program has a file of the download open: a build, the game, an antivirus scan. Close it and try again. |
| "macOS runs this app from a read-only copy" | Drag the app onto Applications in the Finder and open it there. |
| The computer went off meanwhile | Start the launcher: it finishes the update or puts back what it had moved. |

Your saves, settings and texture packs are in the data folder, which no update touches. The first **Play** after an update builds the game again where its code has changed.

## Nothing happens when you open it

- **Linux:** in a terminal in the download's folder, start `./"Play Billy Hatcher"` and read what it says. "Permission denied": `chmod -R u+x .` there, or unpack it on a Linux drive: a USB stick or SD card formatted as FAT doesn't keep which files are programs. A line with `GLIBC_`: the system is older than the download is made for (glibc 2.35: Ubuntu 22.04, Debian 12, SteamOS 3).
- **Mac:** the first time, macOS stops an app that isn't signed by an Apple developer account. System Settings, Privacy & Security, **Open Anyway**.
- **Windows:** "Windows protected your PC": **More info**, **Run anyway**.

## The game doesn't start

| Message | What to do |
|---|---|
| "The game needs a graphics driver with Vulkan 1.3", "no Vulkan loader was found", "the Vulkan loader is older than 1.3", "no GPU here has what the renderer needs" | Install the newest driver for the graphics card from its maker; on Linux, Mesa's Vulkan drivers (`mesa-vulkan-drivers` on Debian and Ubuntu) or NVIDIA's. A card without Vulkan 1.3 can't run the game. |
| "This account may not use the graphics card" (Linux) | Add your account to the groups `render` and `video` (`sudo usermod -aG render,video $USER`), then log in again. |
| "Play Billy Hatcher is already open for this folder" | Look for its window; while the game runs it is hidden, so close the game first. |

A setting that makes the game unplayable: close it and rename `billy.ini` in the data folder. It starts with the default settings, and the renamed file keeps yours.

## Saves

- Each save is a `.gci` file in its card's folder in the data folder. **Previous saves**, on the settings' **Game** page, lists the copies made of it, by date, and puts one back.
- A message names a file in the card's folder that can't be read. Move that file out of the folder; the other saves are used meanwhile.
- **More** in the launcher backs the saves up into one file and takes such a file in again.

## Steam Deck

Build the game once in desktop mode, plugged in, then **Add to Steam** and play from the game mode. If the buttons do nothing, choose the **Gamepad** layout in Steam's controller settings. An SD card works if the Deck has formatted it itself.

## Picture, sound and controllers

- **Slow or uneven:** F3 shows the frame times and what limits them. On the settings' **Display** page, press **Low-end** or **Balanced**.
- **The wrong graphics card draws** (a laptop with two): choose the other under **Graphics device** on the **Display** page.
- **The picture is wrong:** tick **Original** on the same page. If the fault goes, one of the settings there causes it.
- **The picture stops while the graphics driver is updated:** the game waits until the card can be used again, and its window can be closed meanwhile.
- **Colours look odd:** on the **Display** page, open **Colours** and press **The game's own colours**.
- **No sound:** on the **Game** page, see that **Sound off** isn't ticked and that **Sound device** is the one you listen to. Without a device the game goes on silently until one is connected.
- **Only one ear hears the sound,** or you use one earbud: tick **The same sound on both sides (mono)**.
- **A controller isn't found** (Linux): install your distribution's `steam-devices` package, then connect the controller again.
- **A button does the wrong thing, or a stick drifts:** the **Controls** page tests the connected controllers (**Test the controllers**) and changes each control; **Back to the defaults** restores them.

## Reporting a problem

**Copy details for a report** in the settings puts the version, the graphics card and the changed settings on the clipboard. F9 captures the next frames for a report. If the game stopped, **Save crash report** in the launcher puts the logs and the newest capture into one file. Say where in the game it happened, and whether it happens again there.
