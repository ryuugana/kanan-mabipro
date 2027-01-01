# Kanan for MabiPro
A fork of [Kanan's New Mabinogi Mod](https://github.com/cursey/kanan-new) with over 100 mods for G13 Mabinogi on MabiPro. It includes every AstralWorld patch, and it loads without replacing any of the game's files.

## Preview
<img width="629" height="722" alt="{98E31259-7465-4B20-92AB-486952A7B1A2}" src="https://github.com/user-attachments/assets/764605ff-8914-403e-b100-72fc7266251a" />

## Download
[Download the latest KananMabiPro.zip here](https://github.com/ryuugana/kanan-mabipro/releases/latest/download/KananMabiPro.zip).

## Install
1. Close the game.
2. Extract KananMabiPro.zip into your MabiPro folder (for example `C:\Nexon\MabiPro`), keeping its folders. That puts:
   * `Kanan.asi` in `system\mss`
   * `Patches.json` in the MabiPro folder, next to `Client.exe`
   * `MabiWiki_Standalone.html`, `MabiCharSim_Standalone.html`, `MabiDamageSkinStudio_Standalone.html` and `MabiFireballFXStudio_Standalone.html` in the MabiPro folder; Kanan opens these pages in your browser
3. Start the game from the MabiPro launcher. The launcher lists `Kanan.asi` as not part of MabiPro; choose to keep it.
4. In game, press **Insert** to open Kanan.

Kanan is loaded by the game's own sound library, which loads every plugin in `system\mss`. No game file is replaced, so the launcher's file check stays happy.

## Using Kanan
* **Insert** opens and closes the menu. You can change the key in Kanan Settings.
* Closing the menu saves your settings to `config.txt` in the MabiPro folder.
* The search box finds mods by name, description or section.
* On first start, Kanan offers a recommended set of mods. You can apply it again later from Kanan Settings.
* Kanan writes what it does to `kananLog.txt` in the MabiPro folder. Include that file when reporting a problem.

## Features
Every mod is off until you turn it on, except those in the recommended set if you choose to apply it.

**Kanan itself**
* Mod menu sorted by topic, with a search box
* Recommended settings for new players
* Custom profiles you can save and load
* Rebindable menu key, and a key to open the housing board
* Adjustable font size for Kanan's windows
* Mod windows you can move without opening the menu
* Log window, and a frame time graph
* Notices when a new version is out (can be turned off)
* Warns before starting when MabiPro has been updated and Kanan has not been updated for the new version yet (the warning can be ignored for that MabiPro version)

**Interface**
* Assistant Character Location: shows where your assistant characters were last
* Chain Cylinder Tint: shows the Chain Cylinder condition icon or tints the character when it's active
* Clear Dungeon Fog: removes the fog of war from dungeon minimaps
* Cooking Overlay: shows a cooking ruler in a see-through window, with adjustable size and color
* Disable Underground Maze Fog: shows the whole map in the underground mazes, keeping the trail of where you have been
* Display Names From Far: shows character, guild and item names from much farther away, without fading
* Dungeon Map Resize: lets you resize the dungeon map
* Enable Minimap Zoom: lets you zoom the minimap on every map
* Enable NPC Equip View: lets you view NPCs' equipment
* Enable Self Right-Click: opens the right-click menu on your own character
* Entity HP: shows HP numbers over monsters and characters, hidden behind open windows and chat bubbles
* Entity Viewer: a window with the clothing, conditions and other details of characters and other entities
* Faster Interface Windows: removes the fade and open/close animations of windows like the character and skill windows
* Font Size: changes the size of TrueType interface text
* Font Style: interface text in TrueType or bitmap fonts
* Follow Player: right-click a player and choose Follow to walk after them; you stop beside them when they stop, and clicking to move somewhere else stops following
* Gold Format: shows gold with commas (46,500), periods (46.500), short (46.5k) or money letters (46k500)
* Hide Monster Info: hides the monster information (name, rank and combat power) shown above monsters while holding ALT
* View Fashion: adds a View Fashion button to the character right-click menu, opening their inventory window with the items they are wearing (read from the client)
* Keep Pet Window Open: keeps the pet window open after summoning a pet
* Large Clock Text: shows the in-game clock in large text
* Meditation Tint: tints characters that are meditating, and can show a Meditation condition icon
* Name Coloring: colors character names by type (player, NPC, pet, enemy)
* No Window Close On Talk: open windows, like your inventory, stay open when you talk to an NPC
* Party Board To Housing: the party board and party buttons open the housing board instead
* Remove Blacklist Button: removes the Blacklist button from other players' right-click menu
* Remove Pet Card Button: removes the Pet Card button from other pets' right-click menu
* Show Clock Minutes: the in-game clock shows exact minutes instead of rounding down to 10
* Show Combat Power: shows the combat power and max HP numbers next to character names
* Show Detailed FPS: shows the detailed frame rate and rendering statistics
* Show Exploration Percent: shows your exploration level and percent in the character window
* Show Hidden Item Stats: adds the stats the game keeps for an item but doesn't show, like a Kite Shield's bonuses or a MabiPro weapon's skill damage boost, to its description
* Show Item Effects: adds the animations, effects and sounds an item is tied to to its description
* Show Item ID: shows each item's ID in its description
* Show Item Price: shows the shop buying and selling price in item descriptions
* Show Negative HP: shows HP below zero instead of stopping at 0
* Show Negative Stats: shows Strength, Dexterity, Intelligence, Will and Luck below zero
* Show Poison Durability: shows how much poison durability is left on poisoned items
* Show Simple FPS: shows a small frames-per-second counter
* Show True Durability: shows exact item durability in descriptions, with item colors
* Show True Food Quality: shows the exact quality number next to the stars on food
* Show True HP: shows your real maximum HP instead of the capped value
* Show Unknown Quest Objectives: shows quest objectives that haven't been revealed yet
* Show Unknown Skill Requirements: shows the hidden requirements for training skills
* Show Unknown Titles: shows every title in the title list, including ones you don't know yet
* Show Unknown Upgrades: shows the requirements of skill ranks you haven't unlocked yet

**Graphics & Camera**
* Bigger L-Rod Lights: makes the light the L-Rod gives off when it detects an artifact much bigger
* Block Critical Hit Effects: hides Critical Hit effects
* Borderless Window: runs the game in a borderless window or borderless fullscreen
* Disable Auto Camera: turns off the automatic camera, handy in Tower Cylinder
* Disable Character Alpha Transparency: characters don't turn see-through when you zoom in close
* Disable Cloud Render: stops clouds from being drawn
* Disable Flashy Dyes: shows flashy dyes on worn equipment as their plain color
* Disable Full Screen Toggle: prevents the game from switching to full screen mode
* Disable Gray Fog: removes the gray distance fog
* Disable Inventory Flashy: shows flashy items in your inventory and on the ground as their plain color
* Disable Lights: turns off most light props, for more FPS in places like Emain Macha
* Disable Player Effects: turns off most player effects, for more FPS in places like Tara's castle
* Disable Screen Flash: disables most effects that flash the whole screen white
* Disable Screen Shake: stops the camera from shaking
* Disable Sunlight Glare: removes the bright sunlight glare and glow
* Display Scaling: makes the game sharp instead of blurry on high resolution screens (1440p, 4K, laptops) with Windows display scaling above 100%
* Field Of View: changes the camera's field of view
* Fix Giant Camera: uses the regular camera for giant characters
* Free Indoor Camera: lets you rotate the camera freely indoors
* Freeze Camera Angle: locks the camera's angle and position, handy for screenshots
* No Render Sky: doesn't draw the sky
* Render Distance: how far away the world is drawn
* Sky Time: keeps the sky looking like daytime or nighttime, whatever the time in game
* Texture Stop: uses the lowest texture detail
* Zoom Limit: lets the camera zoom out farther

**Combat & Skills**
* Always Enable Attack with Pet: always lets you attack with your pet
* Combat Mastery Swap: attacking with no skill loaded loads a skill of your choice instead, like Smash
* Default Ranged Swap: uses another ranged skill in place of Ranged Attack (Magnum Shot, Arrow Revolver, Support Shot, Mirage Missile, Crash Shot)
* Delag Skill: reduces skill lag
* Disable Skill Locks: lets you use other skills right after Flame Burst
* DPS Meter: shows your damage per second
* Elf Lag Fix: stops ranged skills misbehaving on high ping by turning off aiming while moving
* Shift-Click Pet Attack: Shift+click on an enemy sends your pet to attack, even with a magic or alchemy skill loaded
* Show Objects In Hide: shows characters and things that are hidden, like elves using Hide
* Target Props: Ctrl-targeting can also pick props while in combat mode
* Target Resting Enemies: lets you target mimics, watermelons, sulfur golems and flying books while they're still resting
* Tick Timer: shows the timing of the game's regeneration ticks
* Use Skills from Hotkey: using a skill loads it and heads for your target; using it again uses it there once it's loaded. Its Hold to Charge option (separate checkbox, works on its own): hold a charging skill's key to keep loading charges (bolts, Thunder, Fireball, Ice Spear, Water Cannon, Flamer, Sand Burst...)

**Range Indicators**
* Effect Areas: shows the area your skill hits around its target (Fireball, Thunder, Hailstorm, Ice Spear, Shock, Crash Shot and more), from when it's loaded until the hits land. Work in progress
* Hurtboxes: a circle under each character showing how big it is to melee attacks, so you can see that big monsters like Ogres and Giant Spiders are reached from much farther away
* Skill Range: a ring on the ground showing how far your loaded skill reaches (cast range, Windmill's area, Final Hit's and Final Shot's teleport range), using the game's own numbers for your character
* Weapon Range: a ring on the ground showing how far your weapon reaches, in melee or with a bow

**Chat & Messages**
* Block Critical Text: hides "Critical Hit!!!" from chat
* Block Party Ads: hides party advertisements
* Block Pet Pickup Messages: hides your pet's item pickup messages
* Block Pet Status Messages: hides your pet's status messages
* Block Spam: hides spam messages from chat
* Block System Spam: hides many system and some combat chat lines, including EXP gained
* Chat Commands: adds chat commands such as .help, .price, .rua, .fleta and .tarlach for where those NPCs are and when that changes, .weather for the weather where you are and what comes next, .sm for today's shadow missions, .tracker to open the Erinn Tracker, and .wiki to open the Mabinogi Wiki
* Chat Mods: adds the time to chat lines, saves chat to a log file and shows it in a window, and copies the messages that scroll across the screen into chat (field bosses, auctions)
* Disable Pet Summon Messages: hides the messages when a pet is summoned
* Disable Skill Rank Up Message: hides the skill rank up message
* No Channel Penalty Message: hides the warning when you change channels during or right after combat
* No SM Clear/Fail Message: hides the Mission Complete and Mission Failed messages
* Remove Chat Restrictions: allows chat spam and repeated messages

**Convenience**
* Auto Login Channel: logs in to the channel you choose automatically
* Auto Mount: accepts requests from other players to ride their mount automatically
* Auto Mute: mutes the game while it's in the background
* Auto Playing Instrument: plays an instrument in a loop for training
* Blacksmith Cursor Fix: stops the cursor jumping in the blacksmith minigame
* Block Ending Ads: stops the ad popup when you close the game
* Enable Cutscene Skip: lets you skip cutscenes
* Enter Remote Shop: opens player shops from any distance
* Erinn Tracker: a page with the weather forecast for every region, with countdowns to clear skies, clouds, rain and thunderstorms, where the moon gates lead each night, today's shadow missions in Taillteann and Tara, and the schedules of the NPCs that come and go (Price, Rua, Fleta and Tarlach), opened in your browser from the Kanan menu (or type .tracker with Chat Commands on); left open while you play, it shows where you are
* Fast Flight: faster turning and climbing while flying
* Fast Nao: Nao appears right away when you revive
* Instant Conversation: NPC conversations show their text at once instead of letter by letter
* Item Split Quantity: the amount the item split window starts at
* Mabinogi Wiki: opens MabiWiki_Standalone.html from the game folder in your browser (the Mabinogi Wiki button at the top of Kanan's window, or type .wiki with Chat Commands on). The wiki comes with the release: an offline wiki of the game's items, enchants, upgrades, set effects, skills (with their stats by rank), monsters, pets, NPCs, quests and regions (maps you can search and download, and each region in 3D with its NPCs and monsters), made from your game's own files the first time you open it, with a 3D viewer. MabiWiki_Hostable, the same wiki as a folder to put on a website, is a separate download
* Move While Talking: lets you walk around while talking to an NPC
* Nao Counter: counts Nao Soul Stone revives
* No Channel Move Denial: removes the check that stops you from changing channels in some situations
* No Landing Height Limit: lets you land your flying mount at any height instead of only close to the ground
* No Mount Timeout: your mount isn't sent away after a while
* No Pet Idle: while you play as your pet, it doesn't wander when you're away from the keyboard
* Perfect Cooking Bar: the cooking bar doesn't shake when adding ingredients
* Pick Up Items Hotkey: a hotkey that picks up the dropped items near your character (the pickup range is adjustable in the mod's options); the key is yours to set too
* Remove Login Delay: removes the 30-second wait to log in again after a disconnect
* Skip Item Drop Animation: items appear on the ground right away instead of playing their drop animation
* Stay As Alchemy Golem: keeps you in control of your golem when it goes out of range
* Talk To Unequipped Ego: lets you talk to your spirit weapon without equipping it
* Time Alarm: alarms at in-game times, like transformation time
* Uncap Alchemy Auto Production: removes the limit on alchemy auto production
* Uncap Auto Production: removes the limit on how many items the production window makes in one go
* Uncap Flying Height: mounts can fly as high as you like
* Warn Drop On All Items: with the game's drop warning on, asks before dropping any item, not only expensive ones

**Screenshots**
* Lossless Screenshots: also saves each screenshot as a PNG
* Screenshot Fix: fixes screenshots not being saved with Windows display scaling above 100%
* Screenshot Quality: the JPEG quality screenshots are saved at

**Performance & System**
* Auto Set MTU: sets your network MTU when you log in or change channels
* CPU Scheduling: fixes freezes on Intel CPUs with performance and efficiency cores
* Crash Diagnostics: logs crashes and saves a crash file (minidump) when the game closes on its own, and warns when Windows' SEHOP setting is about to close the game
* Disable Nagle: sends network messages right away, for less lag
* Max Frame Rate: limits the frame rate, with a separate limit while the game is in the background
* Overlay Detection: warns about overlays like MSI Afterburner/RTSS that can hide Kanan's menu
* Thread Priority: raises the game's main thread priority, so it runs first when other programs are busy

**Fun**
* Basic Ghost Lock: aim and use non-target skills on other players
* Derandomize Login Screen: always shows the Morrighan statue on the login screen
* Naked Mode: draws characters without their clothes, but keeps their face and hair
* Far Dice Throw: throw dice much farther away

**Debug**
* Debug Wireframe Mode: draws the world as a wireframe

## Requirements
* Windows, and MabiPro installed with its launcher.
* Nothing else to install: Kanan includes the Visual C++ runtime it needs.

## Building

### Windows
* Visual Studio 2022 with the v143 C++ build tools and Windows 10 SDK 10.0.26100.0. The release workflow builds on GitHub's `windows-2025` runner, which has Visual Studio 2022 17.14 (MSVC 14.44, v143 toolset) and Windows SDK 10.0.26100.0.
* Open `Kanan.sln` and build **Release | x86**. The build makes `Release\Kanan.asi`, copies `Patches.json` next to it, and generates the standalone pages `Release\MabiWiki_Standalone.html` and `Release\MabiCharSim_Standalone.html`.

### Linux
Kanan can be built on Linux from the same project files without installing Visual Studio. The build script reads the source lists and settings from the `.vcxproj` files, compiles with Microsoft's v143 `cl.exe` running under Wine, and links with `lld-link`.

Prerequisites:
* Python 3.
* Wine (`wine64` or `wine` on `PATH`, or Steam's Proton/GE-Proton, which is detected automatically). Set `KANAN_WINE=/path/to/wine64` to use a specific Wine binary.
* LLVM tools: `llvm-rc`, `llvm-lib`, and `lld-link`. They are found on `PATH` or in the usual Homebrew/LLVM install locations; set `KANAN_LLVM_BIN=/path/to/llvm/bin` to point at a specific directory.
  * Debian/Ubuntu: `sudo apt install llvm lld python3 curl tar msitools wine`
  * Fedora: `sudo dnf install llvm lld python3 curl tar msitools wine`
* For the one-time compiler/SDK setup only: `curl`, `tar`, and `msiextract` (from `msitools`).

First-time setup (downloads the Windows SDK headers/libraries and the MSVC v143 x64 compiler; no root needed, everything goes under `~/.local/share/kanan-linux-build`):
```sh
Scripts/linux/setup.sh
```
This accepts the Microsoft Visual Studio and Windows SDK license terms on your behalf.

Build:
```sh
python3 Scripts/linux/build.py          # Release (default)
python3 Scripts/linux/build.py test     # Test
```
The output goes to `x64/Release/version.dll` (with its `version.map`) and `x64/Release/Update.exe` (or `x64/Test/` for test builds), with `Patches.json` copied alongside; intermediate files are kept in `build/linux/`, which is git-ignored. The standalone HTML pages (`MabiWiki_Standalone.html`, `MabiCharSim_Standalone.html`) are generated by PowerShell build steps and are not produced by the Linux script.

Paths can be overridden with environment variables if you installed the tools elsewhere: `KANAN_TOOLS_DIR` (default root for the SDK and MSVC, `~/.local/share/kanan-linux-build`), `KANAN_WINSDK_DIR`, `KANAN_MSVC_DIR`, `KANAN_LLVM_BIN`, `KANAN_WINE`, and `KANAN_BUILD_DIR` (intermediates, `build/linux`).

## Credits
Many original patches and ideas came from these projects:
* AstralWorld (Fantasia)
* MAMP
* JAP
* Gerent/GerentxNogi
* MNG
* Noginogi-Party
* DataCami
