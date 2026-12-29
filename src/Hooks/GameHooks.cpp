#include "GameHooks.h"
#include "HookShared.h"
#include "ColorCodeHook.h"
#include "../Memory/SigManager.h"
#include "../Commands/CommandManager.h"
#include "../Modules/ModuleManager.h"
#include "../Modules/Player/AnyOffhand.h"
#include "../Modules/Visual/Swing.h"
#include "../Modules/Visual/HotbarAnimation.h"
#include "../Modules/Visual/Chams.h"
#include "../SDK/Actor/MobEffects.h"
#include "../Core/Logger.h"

std::atomic<bool> GameHooks::g_freeCamGhostDrawn{ false };

void GameHooks::ResetFreeCamGhostFrame() {
    g_freeCamGhostDrawn.store(false, std::memory_order_relaxed);
}

bool GameHooks::HooksReady() {
    return gh::HooksInstalled();
}

void GameHooks::Initialize() {
    LOG_INFO("Scanning signatures", "GameHooks");
    SigManager::GetInstance().Initialize();

    CommandManager::GetInstance().Initialize();

#ifdef SUNSTEAD_BARITONE_ONLY
    // Pathfinder-only build: install just the hooks the walker needs.
    InstallFreelookHooks();        // Options::getPerspective + _updatePlayer (drives OnUpdate)
    InstallWorldOverrideHooks();   // Dimension::getTimeOfDay / getSkyColor (live dimension)
    InstallChatHooks();            // .goto command input
    InstallCursorCaptureHooks();   // remembers the ClientInstance (the usual lookup fails on 26.70.3)
    InstallScreenHooks();          // publishes the current screen name; must be the LAST hook
    gh::SetHooksInstalled();
    LOG_INFO("Game hooks initialized (pathfinder-only)", "GameHooks");
    return;
#endif

    InstallGammaHook();
    InstallGameModeHooks();
    InstallFreelookHooks();
    InstallItemPhysicsHooks();
    InstallWorldOverrideHooks();

    InstallRenderLevelHook();
    InstallChatHooks();
    InstallInputHooks();
    InstallNetworkHooks();

    AnyOffhand::InstallHooks();
    Swing::InstallHooks();
    HotbarAnimation::InstallHooks();
    Chams::InstallHook();

    InstallNametagHook();
    InstallBlockSourceHooks();
    InstallAttackHook();
    InstallSlowdownHook();

    SDK::MobEffects::Initialize();

    InstallScreenHooks();
    InstallCameraHooks();
    InstallNoFireHooks();

    ColorCodeHook::Initialize();

    gh::SetHooksInstalled();

    LOG_INFO("Game hooks initialized", "GameHooks");
}

void GameHooks::Shutdown() {
    ColorCodeHook::Shutdown();
}
