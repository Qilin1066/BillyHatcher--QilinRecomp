Billy Hatcher for Android — setup guide
=======================================

START HERE: THE APK (NO PC NEEDED)
Each release has BillyHatcher--QilinRecomp-<version>-android.apk. It builds
the game on the phone itself from your own disc image. Your phone needs
Android 13+, ARM64 and a Vulkan 1.3 GPU driver, and free storage for a copy
of the image plus the build's files (the app checks the room first).
1. Download the APK on the phone and tap it to install (allow installs from
   your browser or file manager if Android asks).
2. Open Billy Hatcher, tap Choose game image and pick your image: .iso, .gcm,
   .ciso, .gcz, .rvz, .wia or .tgc, also in a .zip or .7z. The app copies
   the image, unpacks it if need be, and checks it.
3. Tap Build game. The build goes on with the screen off or another app in
   front; a notification shows how far it is, and Stop build stops it. What
   is compiled is kept, so the next build goes on from there.
4. Tap Play.

OLDER: BUILD THE APP ON A WINDOWS PC
Requires a 64-bit Intel/AMD Windows PC, an internet connection, several GB
of free storage, and your own USA game image (GEZE8P, revision 0); the European
(GEZP8P) and Japanese (GEZJ8P) revision 0 images are taken too.
Your phone needs Android 13+, ARM64 and a Vulkan 1.3 GPU driver.
This is an experimental Android build; physical-device testing is needed.

1. Download the release's android-setup-windows-x64.zip and extract the
   WHOLE ZIP. Open Set up Billy Hatcher for Android.exe on your Windows PC.
2. Choose your game image: .iso, .gcm, .ciso, .gcz, .rvz, .wia or .tgc, also in
   an archive (.zip, .7z) or in parts (.001, .part1, .z01). The phone takes one
   file: an image in parts has to be put together before step 4.
3. Click Create Android app. Missing tools are installed automatically:
   this first setup downloads Python, Java and the Android build tools
   from their official sources; allow time for it to finish.
4. When the app is ready, click Save Android app. Save BillyHatcher-Android.apk
   somewhere easy to find, then copy it AND your game image to your phone.
5. On the phone, tap BillyHatcher-Android.apk to install it. Allow installation
   from your file manager if Android asks.
6. Open Billy Hatcher on the phone, tap Choose game image and select the same
   image used on your PC. Wait for the copy to finish, then tap Play.

The PC creates the Android app; the phone installs and plays it.
Your game and the finished app stay local. No game data is uploaded.

OPTIONAL: INSTALL BY USB
After creating the app, connect one phone, enable USB debugging in its
Developer options and accept the phone's authorisation prompt. Click Install
by USB in the Windows window. Then open Billy Hatcher on the phone and choose
its game image as above. Save Android app is the simpler file-copy option.

IF YOU STOP OR SOMETHING FAILS
Your game selection is remembered. Click Create Android app again to retry;
completed work is reused. New game images and kit versions get their own
build folder automatically. Options & build details contains logs, manual
Install dependencies, a custom build-folder option and the build-job limit.
Use one build job on a low-memory PC (about 1.5 GB RAM per compiler job).
If reporting a problem, include the log and say which step stopped.

PLAYING ON YOUR PHONE
Use touch controls or connect a controller. The touch controls are the
GameCube controller as the PC game maps it: the stick at the bottom left;
A, with B, X and Y around it, at the bottom right and Z above them; L and R
at the sides; Start at the top. Put a finger down anywhere else on the right
half and drag it to turn the camera (the C-stick). Several fingers work at
once. Tap Settings in-game (or use Android's Back) for the touch-operated
settings menu, which pauses the game and has Quit the game. Controls &
setup help has the details. Switch off "Use touch controls" in the app's
start screen to play with a controller only.
The game's reset and restoring a save close the game for a moment and open
it again.

MANUAL BUILD: WINDOWS, LINUX OR MACOS
Advanced users can download android-arm64.zip instead of the Windows setup.
1. Unpack the matching desktop release. Its kit/ folder supplies qilin,
   qilin-disc and qilin-dsp. Use the same kit version on both platforms.
2. Install Python 3.10+, JDK 17 and Android SDK tools: Platform 35,
   Build Tools 35.0.0, NDK 29.0.14206865 and CMake 3.31.6, from their
   official sources. Set ANDROID_HOME and JAVA_HOME. Gradle 8.12 downloads
   on the first build. A separate NDK r29 can be supplied with --ndk.
3. From the folder containing build-apk.py:
   python build-apk.py "/path/to/your-disc.iso" --tools "/path/to/desktop/kit" --work "/path/to/android-build"
   Choose a new/empty build folder. To retry, add --resume with the same
   disc, kit and folder. --jobs 1 reduces memory use.
4. Your finished app is android-build/BillyHatcher-Android.apk. Install it
   on your phone, choose the same game image in the app and tap Play.

BUILDS, UPDATES AND PRIVACY
Build folders and verified tools live under
%LOCALAPPDATA%/qilin/billy-android-builder. The app is a non-debuggable personal
build signed with your PC's local Android key. The same key used by older
versions is reused (normally %USERPROFILE%/.android/debug.keystore). Keep
that key for future app updates. No shared key is supplied in the download.
Generated code and personal APKs contain your game's code: keep them private.
Public downloads contain only the runtime, setup app, tools and notices.

DOWNLOADED TOOLS
The Windows setup downloads Python, Java (Eclipse Temurin OpenJDK 17) and
the Android build tools from their official sources, at the pinned URLs and
SHA-256 digests in dependencies.json. They are downloaded on your PC and
kept in their own installations; they are not included in the ZIP. Android
SDK Manager verifies the SDK packages it installs. Gradle's download also
has its pinned checksum.

REPORTING RESULTS
Use Save troubleshooting log on the start screen. Report the phone/tablet
model, Android version, chipset/GPU, driver version if known, kit version,
and what worked or failed. Test launching, the movies, playing a stage,
sound, the touch stick, camera drags, several fingers at once (moving,
pressing A and turning the camera together), controller input, touching the
settings menu, background/resume, saving, and reopening the app.
Disc imports are in the app's external files folder; saves, settings and
logs are private app files. Uninstalling clears them: tap Export saves first,
and Import saves to bring them back.

Source: https://github.com/Qilin1066/BillyHatcher--QilinRecomp
The release's matching source archive/tag includes the runtime and build
scripts; dependency versions and licences are in CMakeLists.txt and
LICENSES/. See LICENSE.txt for this project's terms; third-party components retain
their own licence terms.
