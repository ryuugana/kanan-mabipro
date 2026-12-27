#include <algorithm>
#include <fstream>
#include <filesystem>
#include <thread>

#include <json.hpp>
#include <String.hpp>
#include <Config.hpp>
#include <FunctionHook.hpp>

#include "Mods.hpp"
#include "Log.hpp"

#include "PatchMod.hpp"

// Misc Mods
#include "AutoSetMTU.hpp"
#include "CookingOverlay.hpp"
#include "CpuScheduling.hpp"
#include "ThreadPriority.hpp"
#include "OverlayDetection.hpp"
#include "CrashDiagnostics.hpp"
#include "DisplayScaling.hpp"
#include "GoldFormat.hpp"
#include "ScreenshotFix.hpp"
#include "LosslessScreenshots.hpp"
#include "DisableNagle.hpp"
#include "BorderlessWindow.hpp"
#include "MaxFrameRate.hpp"
#include "EntityHP.hpp"
#include "BuffIndicators.hpp"
#include "DamageSkins.hpp"
#include "FireballEffect.hpp"
#include "SkillHotkey.hpp"
#include "PickUpItems.hpp"
#include "MeditationTint.hpp"
#include "ChainCylinderTint.hpp"
#include "UIScale.hpp"
#include "FieldOfView.hpp"
#include "StatusUI.hpp"
#include "SkipItemDropAnimation.hpp"
#include "DisablePetPreview.hpp"
#include "ShiftPetAttack.hpp"
#include "Follow.hpp"
#include "HideMonsterInfo.hpp"
#include "ViewFashion.hpp"
#include "SkillRange.hpp"
#include "WeaponRange.hpp"
#include "Hurtboxes.hpp"
#include "EffectAreas.hpp"
#include "MusicBuffTracker.hpp"
#include "RainCloudTracker.hpp"

// Patch Mods
#include "CombatMasterySwap.hpp"
#include "DefaultRangedSwap.hpp"
#include "DisableFlashyDyes.hpp"
#include "DisableUndergroundMazeFog.hpp"
#include "DisableNighttime.hpp"
#include "DisplayNamesFar.hpp"
#include "FarDiceThrow.hpp"
#include "ItemSplitQuantity.hpp"
#include "LargeClockText.hpp"
#include "MiddleClickCameraFix.hpp"
#include "ModifyFontSize.hpp"
#include "ModifyRenderDistance.hpp"
#include "NameColoring.hpp"
#include "ModifyZoomLimit.hpp"
#include "ScreenshotQuality.hpp"
#include "ShowCombatPower.hpp"
#include "ShowExplorationPercent.hpp"
#include "ShowHiddenItemStats.hpp"
#include "ShowItemEffects.hpp"
#include "ShowItemID.hpp"
#include "ReturnCouponTracker.hpp"
#include "ShowPoisonDurability.hpp"
#include "ShowTrueDurability.hpp"
#include "ShowTrueFoodQuality.hpp"
#include "ShowTrueHP.hpp"
#include "HailstormCharges.hpp"
#include "TargetProps.hpp"
#include "TimeAlarm.hpp"
#include "UnicodeClipboard.hpp"
#include "UserCommands.hpp"
#include "MabiTrackers.hpp"
#include "MabiWiki.hpp"
#include "MabiCharSim.hpp"
#include "AutoMute.hpp"
#include "DisableFlashy.h"
#include "FontStyle.hpp"
#include "SelectiveNakedMode.hpp"
#include "BiggerLRodLights.hpp"

// Message Mods
#include "AutoLoginChannel.hpp"
#include "AutoMount.hpp"
#include "AutoPlayingInstrument.hpp"
#include "BlockSpam.hpp"
#include "DpsMeter.hpp"
#include "GetInfo.hpp"
#include "MessageViewer.hpp"
#include "ChooseLoginNode.hpp"
#include "ChatLog.hpp"
#include "ChatTranslator.hpp"
#include "EntityViewer.hpp"
#include "MaintLogin.hpp"
#include "NaoCounter.hpp"
#include "TickTracker.hpp"
#include "OpenProgram.hpp"


using namespace std;
using namespace std::filesystem;
using nlohmann::json;

namespace kanan {
    Mods::Mods(std::string filepath)
        : m_filepath{ move(filepath) },
        m_mods{},
        m_patchMods{},
        m_modsMutex{}
    {
        log("[Mods] Entering cosntructor.");
        log("[Mods] Leaving constructor.");
    }

    void Mods::loadTimeCriticalMods() {
        log("[Mods] Loading time critical mods...");

        //addMod(make_unique<UseDataFolder>());
        //addMod(make_unique<LoginScreen>());

        // Time critical mods need to have their settings loaded from the config
        // right away.
        Config cfg{ m_filepath + "/config.txt" };

        for (auto& mod : m_mods) {
            mod->onConfigLoad(cfg);
        }

        log("[Mods] Finished loading time critical mods.");
    }

    void Mods::loadMods() {
        log("[Mods] Loading mods...");

        // Load all patch .json files.
        for (const auto& p : directory_iterator(m_filepath)) {
            auto& path = p.path();

            if (path.extension() != ".json") {
                continue;
            }

            // Skip Kanan data/state JSON files that are not PatchMod definitions.
            auto fname = path.filename().string();
            transform(fname.begin(), fname.end(), fname.begin(), [](unsigned char c) { return (char)tolower(c); });
            if (fname == "kananbufftimers.json" || fname == "kananbuffpotions.json" || fname == "kananflyers.json" || fname == "kananchattranslatecache.json") {
                continue;
            }

            // Load patches from the patches json file.
            ifstream patchesFile{ path };

            if (!patchesFile) {
                log("Failed to load patches file: %s", path.string().c_str());
                continue;
            }

            try {
                json patches{};

                patchesFile >> patches;

                if (!patches.is_array()) {
                    continue;
                }

                for (auto& patch : patches) {
                    // Create the new PatchMod
                    auto patchMod = make_unique<PatchMod>();

                    // Load it from json.
                    *patchMod = patch;

                    addPatchMod(patchMod->getCategory(), move(patchMod));
                }
            }
            catch (const exception& e) {
                log("[Mods] Failed to parse patches JSON %s: %s", path.string().c_str(), e.what());
            }
        }

        // Patches.json's patches only change the game's code, and some change what it does while it's
        // still starting (like Derandomize Login Screen, which the login screen reads once when it's
        // built), so their settings are applied as soon as they're loaded rather than on Kanan's first
        // frame. The rest of the settings are loaded as usual later, which applies these again (the
        // original bytes are only saved the first time).
        {
            Config cfg{ m_filepath + "/config.txt" };

            for (auto& [category, mods] : m_patchMods) {
                for (auto& mod : mods) {
                    mod->onConfigLoad(cfg);
                }
            }
        }

        // Sections: what the mod is about, for players looking for it (Patches.json gives each
        // patch's section as its category).
        const string ui = "Interface";
        // Hooks the mods below make are turned on as each is added, once it has kept them (see
        // FunctionHook::setDeferEnabling); patches, like those above, aren't hooks and aren't delayed.
        FunctionHook::setDeferEnabling(true);

        const string graphics = "Graphics & Camera";
        const string combat = "Combat & Skills";
        // Rings and marks on the ground: how far you reach, and what you can reach.
        const string ranges = "Range Indicators";
        const string chat = "Chat & Messages";
        const string convenience = "Convenience";
        const string screenshots = "Screenshots";
        const string system = "Performance & System";
        const string fun = "Fun";
        const string debug = "Debug";

        m_sections = { ui, graphics, combat, ranges, chat, convenience, screenshots, system, fun, debug };

        addPatchMod(convenience, make_unique<AutoMute>(), "Auto Mute", "Mutes the game's sound while it's in the background.");
		addPatchMod(graphics, make_unique<DisableFlashy>(), "Disable Inventory Flashy",
            "Shows flashy items in your inventory and on the ground as their plain color.");
        addPatchMod(ui, make_unique<FontStyle>(), "", "Switch in-game UI text between smooth TrueType fonts and crisp classic bitmap fonts.");
        addPatchMod(combat, make_unique<DefaultRangedSwap>(), "",
            "Replaces basic Ranged Attack with another archery skill (Magnum Shot, Arrow Revolver, Support Shot, "
            "Mirage Missile, or Crash Shot).");
        addPatchMod(graphics, make_unique<DisableFlashyDyes>());
        addPatchMod(graphics, make_unique<DisableNighttime>());
        addPatchMod(graphics, make_unique<MiddleClickCameraFix>());
        addPatchMod(ui, make_unique<DisableUndergroundMazeFog>());
        addPatchMod(ui, make_unique<DisplayNamesFar>());
        addPatchMod(graphics, make_unique<BiggerLRodLights>(), "",
            "Makes the L-Rod's detection glow much larger so hidden artifacts are easier to spot.");
        addPatchMod(ui, make_unique<NameColoring>(), "", "Colors character names by type (player, NPC, pet, enemy).");
        addPatchMod(ui, make_unique<LargeClockText>(), "", "Shows the in-game clock in large text.");
        addPatchMod(fun, make_unique<FarDiceThrow>(), "", "Throw dice much farther away.");
        addPatchMod(fun, make_unique<SelectiveNakedMode>(), "", "Hides all worn clothing and armor while keeping faces and hairstyles visible.");
        addPatchMod(ui, make_unique<ShowCombatPower>(), "", "Shows the combat power and max HP numbers next to character names.");
        addPatchMod(ui, make_unique<ShowExplorationPercent>(), "",
            "Shows your exploration level and percent in the character window.");
        addPatchMod(ui, make_unique<ShowItemID>(), "", "Shows each item's ID in its description.");
        addPatchMod(ui, make_unique<ShowPoisonDurability>());
        addPatchMod(ui, make_unique<ShowTrueFoodQuality>());
        addPatchMod(ui, make_unique<ShowTrueHP>());
        addPatchMod(ui, make_unique<HailstormCharges>());
        addPatchMod(combat, make_unique<TargetProps>());
        addPatchMod(chat, make_unique<UnicodeClipboard>());
        addPatchMod(chat, make_unique<UserCommands>());

        for (auto& categories : m_patchMods) {
            auto& mods = categories.second;

            sort(mods.begin(), mods.end(), [](const auto& a, const auto& b) {
                return a->getName() < b->getName();
            });
        }

#ifdef TEST
        // There is only one node left (the slowest one)
        addMessageMod(make_unique<ChooseLoginNode>(), debug, "Choose Node", "Chooses the login server node.");
        addMessageMod(make_unique<MaintLogin>(), debug, "Maintenance Login", "Logs in during maintenance.");
        addMessageMod(make_unique<MessageViewer>(), debug, "Message Viewer", "Shows the network messages the game sends and receives.");
        addMod(make_unique<OpenProgram>(), debug, "Open Program", "Opens any program or file you choose.");
#endif

        addMessageMod(make_unique<AutoLoginChannel>(), convenience, "Auto Login Channel",
            "Logs in to the channel you choose automatically.");
        addMessageMod(make_unique<AutoMount>(), convenience, "Auto Mount",
            "Accepts mount requests automatically.");
        addMod(make_unique<PickUpItems>(), convenience, "Pick Up Items Hotkey",
            "Press a hotkey to pick up every dropped item within reach (the distance at which the character picks items up without walking).");
        addMessageMod(make_unique<AutoPlayingInstrument>(), convenience, "Auto Playing Instrument",
            "Plays instrument in a loop for training.");
        addMessageMod(make_unique<BlockSpam>(), chat, "Block Spam", "Hides spam messages from chat.");
        addMod(make_unique<CookingOverlay>(), ui, "Cooking Overlay", "Shows an on-screen guide bar to help measure ingredients accurately while cooking.");
        addMessageMod(make_unique<DpsMeter>(), combat, "DPS Meter", "Shows your damage per second.");
        addMessageMod(make_unique<GetInfo>(), "", "", "");
        addMessageMod(make_unique<MusicBuffTracker>(), "", "", "");
        addMessageMod(make_unique<RainCloudTracker>(), "", "", "");
        addMessageMod(make_unique<NaoCounter>(), convenience, "Nao Counter", "Counts Nao Soul Stone revives.");
        addMessageMod(make_unique<TickTimer>(), combat, "Tick Timer", "Shows a live countdown bar for the game's HP, MP, and Stamina recovery ticks.");
        // Keep ChatLog below ScrollingMessageToChat to log the messages
        addMessageMod(make_unique<ChatLog>(), chat, "Chat Mods", "Adds timestamps to chat, logs chat history to file, and routes field boss/auction notices to chat.");
        addMessageMod(make_unique<ChatTranslator>(), chat, "Chat Translator", "Automatically translates incoming player chat and lets you translate what you type (.tr <lang>).");
        addMod(make_unique<DisableNagle>(), system, "Disable Nagle", "Sends game packets immediately instead of batching them, reducing combat and skill lag.");
        addMod(make_unique<BorderlessWindow>(), graphics, "Borderless Window", "Runs the game in a borderless window or fullscreen window.");
        addMod(make_unique<EntityViewer>(), ui, "Entity Viewer", "Opens a window to inspect nearby players, monsters, and NPCs (gear, buffs, stats, and colors).");
        addMod(make_unique<FieldOfView>(), graphics, "Field Of View", "Adjusts how wide the camera sees (higher values show more of the world at once).");
        addMod(make_unique<DisplayScaling>(), graphics, "Display Scaling",
            "Keeps the game sharp instead of blurry on high-DPI monitors (1440p, 4K, laptops) using Windows display scaling.");
        addMod(make_unique<MaxFrameRate>(), system, "Max Frame Rate", "Caps the game's frame rate (FPS), with a separate limit when the window is in the background.");
        addMod(make_unique<EntityHP>(), ui, "Entity HP", "Shows HP numbers over monsters and characters.");
        addMod(make_unique<DamageSkins>(), ui, "Damage Skins",
            "Customizes floating combat damage numbers with different visual styles, crit effects, and cleaner stacking.");
        addMessageMod(make_unique<FireballEffect>(), graphics, "Fireball Effect",
            "Changes Fireball's visual effects to different Mabinogi Fireball Effect Change Card styles.");
        addMod(make_unique<BuffIndicators>(), ui, "Buff Indicators",
            "Shows active buffs, music buffs, debuffs, toggles, food, and potion timers in a movable icon bar, plus extra status icons under player names.");
        addMod(make_unique<MeditationTint>(), ui, "Meditation Tint",
            "Tints characters that are meditating with a custom color.");
        addMod(make_unique<ChainCylinderTint>(), ui, "Chain Cylinder Tint",
            "Tints characters that have Chain Cylinder enabled with a custom color.");
        //addMod(make_unique<UIScale>(), ui, "UI Scale", "Makes the game's interface bigger, with sharp or smooth text.");
        //addMod(make_unique<StatusUI>());
        addMod(make_unique<AutoSetMTU>(), system, "Auto Set MTU", "Automatically adjusts your Windows network packet size (MTU) on login or channel change to help reduce lag.");
        addMod(make_unique<CombatMasterySwap>(), combat, "Combat Mastery Swap",
            "When attacking with no skill ready, automatically loads a chosen skill (such as Smash) instead.");
        addMod(make_unique<SkillHotkey>(), combat, "Use Skills from Hotkey",
            "Press a skill hotkey to load and run toward your target, press again to cast, or hold a bolt key to keep charging.");
        addMod(make_unique<ShiftPetAttack>(), combat, "Shift-Click Pet Attack",
            "Shift+click an enemy to send your pet, even with a skill loaded.");
        addMod(make_unique<Follow>(), ui, "Follow Player",
            "Adds a Follow button to the character right-click menu that makes you follow that player until you click to move.");
        addMod(make_unique<SkillRange>(), ranges, "Skill Range",
            "Shows how far your loaded skill reaches.");
        addMod(make_unique<WeaponRange>(), ranges, "Weapon Range",
            "Shows how far your weapon reaches.");
        addMod(make_unique<Hurtboxes>(), ranges, "Hurtboxes",
            "Draws ground rings showing each character and monster's melee hit area.");
        addMod(make_unique<EffectAreas>(), ranges, "Effect Areas",
            "Draws the area of effect (AoE) your skills will hit on the ground.");
        addMod(make_unique<ItemSplitQuantity>(), convenience, "Item Split Quantity",
            "Sets the default stack quantity pre-filled when splitting items.");
        addMod(make_unique<SkipItemDropAnimation>(), convenience, "Skip Item Drop Animation",
            "Items appear on the ground right away instead of playing their drop animation.");
        addMod(make_unique<ModifyFontSize>(), ui, "Font Size", "Changes the text size of the game's interface when TrueType fonts are active.");
        addMod(make_unique<ModifyRenderDistance>(), graphics, "Render Distance", "Increases how far away terrain, buildings, and objects stay visible.");
        addMod(make_unique<ModifyZoomLimit>(), graphics, "Zoom Limit", "Lets the camera zoom out farther.");
        addMod(make_unique<ScreenshotQuality>(), screenshots, "Screenshot Quality", "Adjusts the JPEG image quality (1-100) for saved screenshots.");
        addMod(make_unique<ShowTrueDurability>(), ui, "Show True Durability",
            "Shows exact item durability in descriptions, with item colors.");
        addMod(make_unique<ShowHiddenItemStats>(), ui, "Show Hidden Item Stats",
            "Shows hidden item bonuses (such as shield melee/ranged defense stats) in item tooltips.");
        addMod(make_unique<ShowItemEffects>(), ui, "Show Item Effects",
            "Shows any special animations, visual effects, or sounds attached to an item in its tooltip.");
        addMessageMod(make_unique<ReturnCouponTracker>(), ui, "Return Coupon Tracker",
            "Displays return destinations on Return Coupons and house owner / region details on Housing Flyers.");
        addMod(make_unique<TimeAlarm>(), convenience, "Time Alarm", "Alarms at in-game times, like transformation time.");
        addMod(make_unique<MabiTrackers>(), convenience, "Erinn Tracker",
            "Opens a live dashboard in your browser for Erinn weather, Moon Gates, daily Shadow Missions, and NPC schedules.");
        addMod(make_unique<MabiWiki>(), convenience, "Mabinogi Wiki",
            "Opens the built-in offline Mabinogi Wiki (items, enchants, skills, and more) in your browser.");
        addMod(make_unique<MabiCharSim>(), convenience, "Character Simulator",
            "Opens the 3D character dress-up & dye simulator in your browser with live character preview.");
        addMod(make_unique<CpuScheduling>(), system, "CPU Scheduling",
            "Prevents stutters and freezes on modern Intel CPUs (12th-gen+) by keeping the game off efficiency cores.");
        addMod(make_unique<ThreadPriority>(), system, "Thread Priority",
            "Gives Mabinogi higher CPU priority so background apps are less likely to cause stutters.");
        addMod(make_unique<OverlayDetection>(), system, "Overlay Detection",
            "Detects conflicting screen overlays (like MSI Afterburner or RTSS) that can block Kanan's menu.");
        addMod(make_unique<CrashDiagnostics>(), system, "Crash Diagnostics",
            "Records detailed crash logs and minidumps if the game unexpectedly crashes.");
        addMod(make_unique<GoldFormat>(), ui, "Gold Format", "Formats gold amounts for easier reading (e.g., 46,500, 46.5k, or 46k500).");
        addMod(make_unique<HideMonsterInfo>(), ui, "Hide Monster Info",
            "Hides the monster information (name, rank and combat power) shown above monsters while holding ALT.");
        addMod(make_unique<ViewFashion>(), ui, "View Fashion",
            "Adds a View Fashion button to the character right-click menu: opens the character's inventory window with the items they are wearing, read from the client instead of the server.");
        addMod(make_unique<ScreenshotFix>(), screenshots, "Screenshot Fix",
            "Fixes broken or missing screenshots when using Windows display scaling above 100%.");
        addMod(make_unique<LosslessScreenshots>(), screenshots, "Lossless Screenshots", "Saves an uncompressed, full-quality PNG copy of every screenshot you take.");
        addMod(make_unique<DisablePetPreview>(), system, "Disable Pet Preview",
            "Hides 3D pet preview models in the Pet window while a pet is summoned to reduce lag.");

        FunctionHook::setDeferEnabling(false);
        FunctionHook::enableDeferred();

        sortMenu();

        log("[Mods] Finished loading mods.");
    }

    void Mods::addMod(std::unique_ptr<Mod>&& mod, const std::string& section, const std::string& name,
        const std::string& description)
    {
        // The mod is made and has kept its hooks: turn them on.
        FunctionHook::enableDeferred();

        scoped_lock<mutex> _{ m_modsMutex };

        const bool isToggle = mod->isToggle();

        m_menu.push_back({ mod.get(), section, name, description, isToggle });
        m_mods.emplace_back(move(mod));
    }

    void Mods::addPatchMod(const std::string& section, std::unique_ptr<PatchMod>&& mod, const std::string& name,
        const std::string& description)
    {
        FunctionHook::enableDeferred();

        scoped_lock<mutex> _{ m_modsMutex };

        m_menu.push_back({ mod.get(), section, name.empty() ? mod->getName() : name,
            description.empty() ? mod->getTooltip() : description, true });
        m_patchMods[section].emplace_back(move(mod));
    }

    void Mods::addMessageMod(std::unique_ptr<MessageMod>&& mod, const std::string& section, const std::string& name,
        const std::string& description)
    {
        FunctionHook::enableDeferred();

        scoped_lock<mutex> _{ m_modsMutex };

        // Mods without a section have nothing to show in the menu.
        if (!section.empty()) {
            const bool isToggle = mod->isToggle();
            m_menu.push_back({ mod.get(), section, name, description, isToggle });
        }

        m_messageMods.emplace_back(move(mod));
    }

    void Mods::sortMenu() {
        // Sections from other patch files go after the known ones.
        for (auto& entry : m_menu) {
            if (find(m_sections.begin(), m_sections.end(), entry.section) == m_sections.end()) {
                m_sections.push_back(entry.section);
            }
        }

        auto sectionIndex = [this](const string& section) {
            return find(m_sections.begin(), m_sections.end(), section) - m_sections.begin();
        };

        auto lowercase = [](string text) {
            transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return (char)tolower(c); });
            return text;
        };

        stable_sort(m_menu.begin(), m_menu.end(), [&](const MenuEntry& a, const MenuEntry& b) {
            if (a.section != b.section) {
                return sectionIndex(a.section) < sectionIndex(b.section);
            }

            if (a.isToggle != b.isToggle) {
                return a.isToggle;
            }

            return lowercase(a.name) < lowercase(b.name);
        });
    }
}
