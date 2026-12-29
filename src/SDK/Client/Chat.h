#pragma once

#include "ChatSender.h"
#include "ClientInstance.h"
#include <string>
#include <cstdio>

// Populated by GameHooks::Initialize from SigManager.
extern uintptr_t g_GuiData_displayClientMessage;
extern uintptr_t g_MinecraftPackets_createPacket;

#ifdef SUNSTEAD_BARITONE_ONLY
// Defined in Baritone.cpp: shows a message as a Sunstead notification.
void SunsteadChatToastFallback(const std::string& text);
#endif

namespace SDK {
namespace Chat {

using SendChatControllerFn = __int64 (__fastcall*)(void* thisPtr);
inline SendChatControllerFn g_oSendChatMessage = nullptr;

inline bool sendMessage(const std::string& text) {
    if (text.empty()) return false;
    ClientInstance* ci = ClientInstance::get();
    if (!ci) return false;
    void* ps = ci->getPacketSender();
    return ps && chat::sendChat((void*)ci, ps, text);
}

inline bool sendCommand(const std::string& command) {
    if (command.empty()) return false;
    ClientInstance* ci = ClientInstance::get();
    if (!ci) return false;
    void* ps = ci->getPacketSender();
    return ps && chat::sendCommand((void*)ci, ps, command);
}

inline bool displayClientMessage(const std::string& text) {
#ifdef SUNSTEAD_BARITONE_ONLY
    // Pathfinder-only: always show client messages as Sunstead notifications. The game's chat
    // function resolves on 1.26.70.3 now, but its output was not visible.
    SunsteadChatToastFallback(text);
    return true;
#endif
    if (!g_GuiData_displayClientMessage) return false;
    ClientInstance* ci = ClientInstance::get();
    if (!ci || !sdk_safe_ptr(ci, 0x200)) return false;
    GuiData* gd = ci->getGuiData();
    if (!gd || !sdk_safe_ptr(gd, 0x40)) return false;
    // {
    //     static int s_checked = 0;
    //     if (s_checked < 4) {
    //         ++s_checked;
    //         GuiData* via650 = *(GuiData**)((uintptr_t)ci + 0x650);
    //         GuiData* via648 = *(GuiData**)((uintptr_t)ci + 0x648);
    //         char b[256];
    //         std::snprintf(b, sizeof(b), "GuiData: vt218=%p CI+0x650=%p CI+0x648=%p",
    //                       (void*)gd, (void*)via650, (void*)via648);
    //         if (gd == via650 && gd != via648) LOG_INFO(b, "SDK");
    //         else LOG_WARN(b, "SDK");
    //     }
    // }
    gd->displayClientMessage(text);
    return true;
}

} // namespace Chat
} // namespace SDK
