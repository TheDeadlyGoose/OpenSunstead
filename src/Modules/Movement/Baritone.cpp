#include "Baritone.h"

#include "../../Core/Logger.h"
#include "../../Render/FrameView.h"
#include "../../SDK/Client/Chat.h"
#include "../../SDK/Render/BoxOverlay.h"
#include "../../SDK/SDK.h"
#include "../../Utils/MiscUtils/ColorUtils.hpp"
#include "../../Utils/MiscUtils/ImRenderUtils.hpp"
#include "../Combat/SilentRotation.h"
#include "../ModuleManager.h"
#include "../Setting.h"
#include "../Visual/Notifications.h"
#include "../../SDK/World/BlockLayoutProbe.h"
#include <cmath>
#include <cstdlib>
#include <vector>

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <imgui.h>

std::atomic<bool>  Baritone::s_silentActive{ false };
std::atomic<float> Baritone::s_silentFwd{ 0.f };
std::atomic<float> Baritone::s_silentStrafe{ 0.f };
std::atomic<bool> Baritone::s_haveRequest{ false };
std::atomic<int>  Baritone::s_reqX{ 0 };
std::atomic<int>  Baritone::s_reqY{ 0 };
std::atomic<int>  Baritone::s_reqZ{ 0 };
std::atomic<bool> Baritone::s_reqStop{ false };
std::atomic<bool> Baritone::s_reqAutoY{ false };

namespace {
// How long OnUpdate may be silent before OnTick takes over (a screen is open,
// so the per-frame hook stopped firing). One tick is 50 ms.
constexpr unsigned long long kExecuteStaleMs = 120;
constexpr int kMaxRecalcs = 4;
constexpr int kMaxStuckHops = 2;
constexpr std::size_t kShortRepathAhead = 10;            // repath to the 10th upcoming node
constexpr unsigned long long kDirectRecoveryMs = 3000;   // walk straight at the next node this long

enum class RecoveryAction { DirectWalk, ShortRepath, FullRepath };

// One rung of the recovery ladder per failure with no progress in between:
// direct walk -> short repath -> full repath. Real progress starts a fresh ladder.
RecoveryAction nextRecoveryStep(int& ladder, bool progressed, bool canDirect, bool canShort) {
    if (progressed) ladder = 0;
    if (ladder == 0) {
        ladder = 1;
        if (canDirect) return RecoveryAction::DirectWalk;
    }
    if (ladder == 1) {
        ladder = 2;
        if (canShort) return RecoveryAction::ShortRepath;
    }
    ladder = 3;
    return RecoveryAction::FullRepath;
}

#ifdef SUNSTEAD_BARITONE_ONLY
constexpr bool kDefaultSilentRotation = false;   // no packet hook in this build
constexpr bool kDefaultToast          = true;    // the chat hook is missing on 1.26.70.3
#else
constexpr bool kDefaultSilentRotation = true;
constexpr bool kDefaultToast          = false;
#endif

// Remove Minecraft colour codes (UTF-8 section sign + char, or a lone 0xA7 + char) and swap
// characters the notification font may lack. firstColor receives 'a' or 'c' if one is seen.
std::string stripFormatting(const std::string& s, char* firstColor) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0xC2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0xA7) {
            if (i + 2 < s.size()) {
                const char code = s[i + 2];
                if (firstColor && !*firstColor && (code == 'a' || code == 'c')) *firstColor = code;
                i += 2;
            } else {
                i += 1;
            }
            continue;
        }
        if (c == 0xA7) {
            if (i + 1 < s.size()) {
                const char code = s[i + 1];
                if (firstColor && !*firstColor && (code == 'a' || code == 'c')) *firstColor = code;
                ++i;
            }
            continue;
        }
        if (c == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            static_cast<unsigned char>(s[i + 2]) == 0x94) {   // em dash
            out += '-';
            i += 2;
            continue;
        }
        out += s[i];
    }
    return out;
}

// One-line state of the local player lookup, for the log when a world check fails.
std::string describeLocalPlayer() {
    SDK::ClientInstance* ci = SDK::ClientInstance::get();
    SDK::Actor* lp = ci ? ci->getLocalPlayer() : nullptr;
    void* sv = lp ? static_cast<void*>(lp->getStateVector()) : nullptr;
    const uintptr_t pa = g_PlatformGameCoreAddr;
    void* bp = (pa && sdk_safe_ptr(reinterpret_cast<void*>(pa), sizeof(void*)))
                   ? *reinterpret_cast<void**>(pa) : nullptr;
    char b[260];
#ifdef SUNSTEAD_BARITONE_ONLY
    std::snprintf(b, sizeof(b), "ci=%p captured=%p lp=%p stateVector=%p pgcGlobal=%p->%p",
                  static_cast<void*>(ci), g_SunsteadCapturedCI, static_cast<void*>(lp), sv,
                  reinterpret_cast<void*>(pa), bp);
#else
    std::snprintf(b, sizeof(b), "ci=%p lp=%p stateVector=%p pgcGlobal=%p->%p", static_cast<void*>(ci),
                  static_cast<void*>(lp), sv, reinterpret_cast<void*>(pa), bp);
#endif
    return b;
}

// Show a Notify message through the Sunstead Notifications module (no chat hook needed).
void showToast(const std::string& msg, const char* title = "Baritone") {
    char color = 0;
    std::string text = stripFormatting(msg, &color);
    // Drop a leading "[Name] " tag; the toast title already says who is talking.
    if (!text.empty() && text[0] == '[') {
        const std::size_t e = text.find("] ");
        if (e != std::string::npos && e < 24) text.erase(0, e + 2);
    }
    if (text.empty()) return;
    (void)color;
    // Info only: ToggleOn/ToggleOff cards append "Enabled"/"Disabled" to the title, which made
    // red error messages read like "Baritone Disabled".
    LOG_INFO(std::string("toast [") + title + "] " + text, "Baritone");
    Notifications::AddNotification(title, text, NotifType::Info);
}
} // namespace

Baritone::Baritone()
    : Module("Baritone", "Pathfinds and walks to a goal (.goto x y z)",
             Category::Movement, 0) {
    // Click-GUI controls (top of the list): type a goal, then press Go.
    mGuiGoal = add<StringSetting>("Goal", "x y z, or x z to find the ground height. ~ is relative, e.g. 100 64 -200, 100 -200 or ~20 ~ ~", "");
    mGuiHere = add<BoolSetting>("Goal = My Position", "Fill Goal with the block you stand on", false);
    mGuiGo   = add<BoolSetting>("Go", "Start pathing to Goal", false);
    mGuiStop = add<BoolSetting>("Stop", "Cancel the current path", false);
    mRenderPath    = add<BoolSetting>("Render Path", "Draw the computed path in the world", true);
    mPathWidth     = add<NumberSetting>("Path Width", "Path line thickness", 2.5f, 1.f, 6.f, 0.5f);
    mRenderNodes   = add<BoolSetting>("Render Nodes", "Mark each path step with a dot", true);
    mMaxNodes      = add<NumberSetting>("Search Limit", "Max cells to expand before giving up (thousands)", 40.f, 5.f, 200.f, 5.f);
    mMaxFall       = add<NumberSetting>("Max Fall", "Greatest drop the path may take, in blocks", 3.f, 1.f, 8.f, 1.f);
    mAllowHighDrops = add<BoolSetting>("High Drops", "Allow the path to drop more than one block; off routes around ledges instead", true);
    mUseWater      = add<BoolSetting>("Use Water", "Swim through water and drop into it from any height", false);
    mAllowDiagonal = add<BoolSetting>("Diagonals", "Allow diagonal steps (corner-safe)", true);
    mAllowParkour  = add<BoolSetting>("Parkour", "Jump one- and two-block gaps", false);
    mAllowSprint   = add<BoolSetting>("Sprint", "Hold sprint on straight runs", true);
    mFaceTravel    = add<BoolSetting>("Silent Rotation", "Report the travel direction to the server without moving your camera", kDefaultSilentRotation);
    mNotify        = add<BoolSetting>("Notify", "Report path progress in chat", true);
    mToast         = add<BoolSetting>("Use Notifications", "Show Notify messages as Sunstead notifications instead of chat (works without the chat hook)", kDefaultToast);
    mDebug         = add<BoolSetting>("Debug", "Log walker state to the console", false);
    canBind = true;
    UpdateSettingsVisibility();
}

void Baritone::UpdateSettingsVisibility() {
    mPathWidth->mVisible   = mRenderPath->mValue;
    mRenderNodes->mVisible = mRenderPath->mValue;
    mMaxFall->mVisible     = mAllowHighDrops->mValue;
    if (mToast) mToast->mVisible = mNotify->mValue;
}

void Baritone::say(const std::string& msg) const {
    if (!mNotify || !mNotify->mValue) return;
    if (mToast && mToast->mValue) { showToast(msg); return; }
    SDK::Chat::displayClientMessage(msg);
}

bool Baritone::ConsumeSilentMove(float& forward, float& strafe) {
    if (!s_silentActive.load(std::memory_order_relaxed)) return false;
    forward = s_silentFwd.load(std::memory_order_relaxed);
    strafe  = s_silentStrafe.load(std::memory_order_relaxed);
    return true;
}

bool Baritone::RequestGoto(int x, int y, int z, std::string* why) {
    auto* self = static_cast<Baritone*>(
        ModuleManager::GetInstance().GetModuleByName("Baritone"));
    if (!self) {
        if (why) *why = "module not registered";
        return false;
    }
    if (!self->IsEnabled()) self->SetEnabled(true);
    s_reqX.store(x); s_reqY.store(y); s_reqZ.store(z);
    s_reqAutoY.store(false);
    s_reqStop.store(false);
    s_haveRequest.store(true);
    return true;
}

bool Baritone::RequestGotoColumn(int x, int z, std::string* why) {
    auto* self = static_cast<Baritone*>(
        ModuleManager::GetInstance().GetModuleByName("Baritone"));
    if (!self) {
        if (why) *why = "module not registered";
        return false;
    }
    if (!self->IsEnabled()) self->SetEnabled(true);
    s_reqX.store(x); s_reqY.store(0); s_reqZ.store(z);
    s_reqAutoY.store(true);
    s_reqStop.store(false);
    s_haveRequest.store(true);
    return true;
}

void Baritone::RequestStop() {
    s_reqStop.store(true);
    s_haveRequest.store(true);
}

std::string Baritone::StatusLine() {
    auto* self = static_cast<Baritone*>(
        ModuleManager::GetInstance().GetModuleByName("Baritone"));
    if (!self) return "§cBaritone is not registered";
    switch (self->mState) {
    case State::Idle:
        return "§7idle — no goal set";
    case State::Searching:
        return "§esearching… §7(" + std::to_string(self->mPathfinder.getExpandedNodeCount()) + " cells)";
    case State::Executing: {
        char b[96];
        std::snprintf(b, sizeof(b), "§awalking §7step %zu/%zu toward %d %d %d",
                      self->mExecutor.getCurrentIndex(), self->mExecutor.getPath().size(),
                      self->mGoalPos.x, self->mGoalPos.y, self->mGoalPos.z);
        return b;
    }
    case State::Failed:  return "§cno path found";
    case State::Arrived: return "§aarrived";
    }
    return "§7unknown";
}

void Baritone::OnEnable() {
    LOG_INFO("Baritone enabled (state " + std::to_string(static_cast<int>(mState)) + ")", "Baritone");
    clearAll();
    say("§7[§bBaritone§7] §fready — use §b.goto <x> <y> <z>");
}

void Baritone::OnDisable() {
    LOG_INFO("Baritone disabled (state " + std::to_string(static_cast<int>(mState)) + ")", "Baritone");
    releaseControl(nullptr);
    clearAll();
}

void Baritone::clearAll() {
    mPathfinder.cancel();
    mGoal.reset();
    mWorld.reset();
    mState = State::Idle;
    mPendingRequest = false;
    mRecalcs = 0;
    mStuckHops = 0;
    mLastExecuteMs = 0;
    mLadder = 0;
    mShortSearch = false;
    mShortTail.clear();
}

void Baritone::releaseControl(const char* message) {
    s_silentActive.store(false, std::memory_order_relaxed);
    SilentRotation::Clear(true);

    SDK::ClientInstance* ci = SDK::ClientInstance::get();
    SDK::Actor* lp = ci ? ci->getLocalPlayer() : nullptr;
    if (lp) mExecutor.stop(lp);
    else mExecutor.stop(nullptr);

    if (message) say(std::string("§7[§bBaritone§7] ") + message);
}

void Baritone::beginSearch() {
    SDK::ClientInstance* ci = SDK::ClientInstance::get();
    SDK::Actor* lp = ci ? ci->getLocalPlayer() : nullptr;
    SDK::BlockSource* bs = ci ? ci->getBlockSource() : nullptr;
    if (!lp || !bs) {
        mState = State::Failed;
#ifdef SUNSTEAD_BARITONE_ONLY
        say(!lp ? "§cno world to search (local player not found; open and close chat once, then retry)"
                : "§cno world to search (block source not found)");
#else
        say(!lp ? "§cno world to search (local player not found)"
                : "§cno world to search (block source not found)");
#endif
        LOG_INFO(std::string("beginSearch failed: ") + describeLocalPlayer() + " bs=" + (bs ? "ok" : "null"),
                 "Baritone");
        return;
    }

    Vec3 pos{};
    if (!SDK::sehGetPos(lp, &pos)) {
        mState = State::Failed;
        return;
    }

    mWorld = std::make_unique<baritone::BlockSourceWorld>(bs);

    // The Block/BlockLegacy layout is hard-coded for 1.26.6x. If the block under the player
    // cannot be named, look for the real offsets in live blocks (a few tries).
    {
        const int fx = static_cast<int>(std::floor(pos.x));
        const int fy = static_cast<int>(std::floor(pos.y - 1.62f));
        const int fz = static_cast<int>(std::floor(pos.z));
        if (SDK::g_blockLayoutProbeTries < 3 &&
            !mWorld->getBlockNow(baritone::BlockPos(fx, fy - 1, fz)).loaded) {
            ++SDK::g_blockLayoutProbeTries;
            SDK::blockprobe::probe(bs, fx, fy, fz);
        }
    }

    // Snap the goal to a standable cell in the same column: `.goto` y values
    // are routinely a block or two off the actual floor.
    baritone::BlockPos goal = mPendingGoal;
    if (mPendingAutoY) {
        // `.goto x z`: take the height from the ground in that column.
        mPendingAutoY = false;
        const std::vector<int> cands = columnStandCandidates(goal.x, goal.z);
        if (cands.empty()) {
            goal.y = static_cast<int>(std::floor(pos.y - 1.62f));
            say("§eThat column is not loaded; using your height.");
        } else {
            goal.y = cands.front();
            mColumnFallback.assign(cands.begin() + 1, cands.end());
        }
        mPendingGoal.y = goal.y;
        if (mDebug->mValue)
            LOG_INFO("auto-height for " + std::to_string(goal.x) + "," + std::to_string(goal.z) +
                     ": y=" + std::to_string(goal.y) + " (" + std::to_string(mColumnFallback.size()) +
                     " lower candidates)", "Baritone");
    }
    const auto standable = [this](const baritone::BlockPos& p) {
        return baritone::MovementGenerator::canStandAt(*mWorld, p, mOptions);
    };
    if (!standable(goal)) {
        for (int r = 1; r <= 6; ++r) {
            if (standable(goal.offset(0, -r, 0))) { goal.y -= r; break; }
            if (standable(goal.offset(0, r, 0))) { goal.y += r; break; }
        }
    }
    mGoalPos = goal;
    mGoal = std::make_shared<baritone::GoalBlock>(goal);

    int sy = (int)std::floor(pos.y - 1.62f);
    for (int probe = 0; probe < 3; ++probe) {
        const auto below = mWorld->getBlockNow(baritone::BlockPos((int)std::floor(pos.x), sy - 1, (int)std::floor(pos.z)));
        if (below.loaded && below.solid) break;
        --sy;
    }

    mOptions.maxExpandedNodes = (std::size_t)(mMaxNodes->mValue * 1000.f);
    mOptions.maxFallHeight = mAllowHighDrops->mValue ? (int)mMaxFall->mValue : 1;
    mOptions.allowWater = mUseWater->mValue;
    mOptions.allowDiagonal = mAllowDiagonal->mValue;
    mOptions.allowParkour = mAllowParkour->mValue;
    mOptions.preferSprint = mAllowSprint->mValue;

    mShortSearch = false;
    releaseControl(nullptr);
    mPathfinder.begin(baritone::BlockPos((int)std::floor(pos.x), sy, (int)std::floor(pos.z)),
                      mGoal, mOptions);
    mState = State::Searching;
}

void Baritone::stepSearch() {
    if (!mWorld) {
        mState = State::Failed;
        return;
    }
    const auto status = mPathfinder.step(*mWorld);

    if (status == baritone::SearchStatus::Searching) {
        if (mDebug->mValue) {
            static unsigned long long last = 0;
            const unsigned long long now = GetTickCount64();
            if (now - last > 400) {
                last = now;
                char b[96];
                std::snprintf(b, sizeof(b), "searching: %zu cells expanded", mPathfinder.getExpandedNodeCount());
                LOG_INFO(b, "Baritone");
            }
        }
        return;
    }

    {
        const char* sn = status == baritone::SearchStatus::Found ? "Found"
                       : status == baritone::SearchStatus::Partial ? "Partial"
                       : status == baritone::SearchStatus::Failed ? "Failed" : "Other";
        LOG_INFO(std::string("search finished: ") + sn + ", expanded " +
                 std::to_string(mPathfinder.getExpandedNodeCount()) + ", goal " +
                 std::to_string(mGoalPos.x) + "," + std::to_string(mGoalPos.y) + "," + std::to_string(mGoalPos.z),
                 "Baritone");
    }

    if (mShortSearch) {
        mShortSearch = false;
        if (status == baritone::SearchStatus::Found) {
            auto shortPath = mPathfinder.getPath();
            if (!shortPath.empty()) {
                shortPath.insert(shortPath.end(), mShortTail.begin(), mShortTail.end());
                mShortTail.clear();
                if (mDebug->mValue) LOG_INFO("short repath ok, rejoining the old path", "Baritone");
                mExecutor.begin(std::move(shortPath));
                mState = State::Executing;
                mLastExecuteMs = GetTickCount64();
                return;
            }
        }
        // The short repath failed: recalculate the whole path (no earlier rung is retried).
        mShortTail.clear();
        if (mDebug->mValue) LOG_INFO("short repath failed, recalculating the whole path", "Baritone");
        if (mRecalcs >= kMaxRecalcs) {
            releaseControl("§cstuck — giving up");
            mState = State::Failed;
            return;
        }
        ++mRecalcs;
        mLadder = 3;
        say("§epath blocked — recalculating");
        beginSearch();
        return;
    }

    // Auto-height goals: when no path to the chosen cell can be found, try the next standing
    // cell lower in the same column. "No path" means: nothing found, the whole reachable area
    // was explored without getting there, or the best the search could do was to end up
    // beside the goal column without being able to reach the goal cell itself.
    bool noPathToGoal = status == baritone::SearchStatus::Failed;
    if (!noPathToGoal && status == baritone::SearchStatus::Partial && !mColumnFallback.empty()) {
        if (mPathfinder.openSetExhausted()) {
            noPathToGoal = true;
        } else {
            const auto partial = mPathfinder.getPath();
            if (!partial.empty()) {
                const baritone::BlockPos e = partial.back().pos;
                noPathToGoal = std::abs(e.x - mGoalPos.x) <= 2 && std::abs(e.z - mGoalPos.z) <= 2 &&
                               !(e.x == mGoalPos.x && e.y == mGoalPos.y && e.z == mGoalPos.z);
            }
        }
    }
    if (!mColumnFallback.empty() && noPathToGoal) {
        mPendingGoal.y = mColumnFallback.front();
        mColumnFallback.erase(mColumnFallback.begin());
        if (mDebug->mValue)
            LOG_INFO("goal cell unreachable, trying y=" + std::to_string(mPendingGoal.y), "Baritone");
        beginSearch();
        return;
    }

    if (status == baritone::SearchStatus::Found || status == baritone::SearchStatus::Partial) {
        auto path = mPathfinder.getPath();
        if (path.size() > 1) {
            if (status == baritone::SearchStatus::Partial)
                say("§epartial path §7(" + std::to_string(path.size()) + " steps) — continuing on arrival");
            else {
                char b[64];
                std::snprintf(b, sizeof(b), "§apath found §7(%zu steps)", path.size());
                say(b);
            }
            mExecutor.begin(std::move(path));
            mState = State::Executing;
            mLastExecuteMs = GetTickCount64();
            mLadder = 0;   // a fresh path starts a fresh recovery ladder
        } else {
            mState = State::Arrived;
            say("§aalready at the goal");
        }
    } else {
        mState = State::Failed;
        say("§cno path found");
        // What the world looks like at the start and goal (L = loaded, S = solid).
        const auto cell = [&](const baritone::BlockPos& p) {
            const auto st = mWorld->getBlockNow(p);
            return "(" + std::to_string(p.x) + "," + std::to_string(p.y) + "," + std::to_string(p.z) +
                   ")L" + (st.loaded ? "1" : "0") + "S" + (st.solid ? "1" : "0");
        };
        baritone::BlockPos sc;
        if (startCell(sc)) {
            LOG_INFO("no path: start below/at/above " +
                     cell(baritone::BlockPos(sc.x, sc.y - 1, sc.z)) + " " + cell(sc) + " " +
                     cell(baritone::BlockPos(sc.x, sc.y + 1, sc.z)) +
                     "; goal below/at " + cell(baritone::BlockPos(mGoalPos.x, mGoalPos.y - 1, mGoalPos.z)) + " " +
                     cell(mGoalPos), "Baritone");
        }
    }
}

// Standing cells (feet Y) in the column x,z, highest first: the solid block under each one has
// room above it. The first one is tried first; the lower ones are fallbacks for when no path
// to it can be found. The scan covers this dimension's own build range, so the Nether roof
// (above y=127) is never offered.
std::vector<int> Baritone::columnStandCandidates(int x, int z) const {
    std::vector<int> found;
    if (!mWorld) return found;
    int bottom = -63;   // overworld defaults if the range cannot be read
    int top = 316;
    int lo = 0, hi = 0;
    if (mWorld->heightRange(&lo, &hi)) {
        bottom = lo + 1;
        top = hi - 1;
    }
    constexpr std::size_t kMaxCandidates = 8;
    for (int y = top; y >= bottom && found.size() < kMaxCandidates; --y) {
        if (baritone::MovementGenerator::canStandAt(*mWorld, baritone::BlockPos(x, y, z), mOptions))
            found.push_back(y);
    }
    return found;
}

bool Baritone::startCell(baritone::BlockPos& out) const {
    SDK::ClientInstance* ci = SDK::ClientInstance::get();
    SDK::Actor* lp = ci ? ci->getLocalPlayer() : nullptr;
    Vec3 pos{};
    if (!lp || !mWorld || !SDK::sehGetPos(lp, &pos)) return false;
    int sy = static_cast<int>(std::floor(pos.y - 1.62f));   // getPos is the eye position
    for (int probe = 0; probe < 3; ++probe) {
        const auto below = mWorld->getBlockNow(baritone::BlockPos(
            static_cast<int>(std::floor(pos.x)), sy - 1, static_cast<int>(std::floor(pos.z))));
        if (below.loaded && below.solid) break;
        --sy;
    }
    out = baritone::BlockPos(static_cast<int>(std::floor(pos.x)), sy, static_cast<int>(std::floor(pos.z)));
    return true;
}

// A short repath targets the 10th upcoming node. When that node is the goal itself the
// "short" search would be the full one, so it is not offered.
bool Baritone::canShortRepath() const {
    const auto& path = mExecutor.getPath();
    const std::size_t idx = mExecutor.getCurrentIndex();
    if (!mWorld || path.size() < 2 || idx == 0 || idx >= path.size()) return false;
    return idx + kShortRepathAhead - 1 < path.size() - 1;
}

bool Baritone::beginShortRepath() {
    if (!canShortRepath()) return false;
    const auto& path = mExecutor.getPath();
    const std::size_t target = mExecutor.getCurrentIndex() + kShortRepathAhead - 1;
    const baritone::BlockPos targetPos = path[target].pos;
    std::vector<baritone::PathNode> tail(path.begin() + static_cast<std::ptrdiff_t>(target) + 1, path.end());
    baritone::BlockPos start;
    if (!startCell(start)) return false;

    releaseControl(nullptr);   // stops the executor and clears its path (tail copied above)
    mShortTail = std::move(tail);

    const std::size_t savedCap = mOptions.maxExpandedNodes;
    mOptions.maxExpandedNodes = std::min<std::size_t>(savedCap, 20000);   // a short search stays short
    mPathfinder.begin(start, std::make_shared<baritone::GoalBlock>(targetPos), mOptions);
    mOptions.maxExpandedNodes = savedCap;
    mShortSearch = true;
    mState = State::Searching;
    return true;
}

void Baritone::applyTravelFacing() {
    float travelYaw = 0.f;
    if (!mFaceTravel->mValue || !mExecutor.consumeTravelYaw(travelYaw)) {
        s_silentActive.store(false, std::memory_order_relaxed);
        return;
    }

    SDK::ClientInstance* ci = SDK::ClientInstance::get();
    SDK::Actor* lp = ci ? ci->getLocalPlayer() : nullptr;
    if (!lp) return;

    SilentRotation::SetSmoothing(0.35f);
    SilentRotation::SetContinuous(travelYaw, lp->getRot().x);
    s_silentFwd.store(1.0f, std::memory_order_relaxed);
    s_silentStrafe.store(0.0f, std::memory_order_relaxed);
    s_silentActive.store(true, std::memory_order_relaxed);
}

void Baritone::stepExecute() {
    SDK::ClientInstance* ci = SDK::ClientInstance::get();
    SDK::Actor* lp = ci ? ci->getLocalPlayer() : nullptr;
    if (!lp || !mWorld) {
        releaseControl("§cworld gone");
        mState = State::Idle;
        return;
    }

    mExecOptions.sprint = mAllowSprint->mValue;
    mExecOptions.faceTravel = mFaceTravel->mValue;

    const auto result = mExecutor.tick(lp, *mWorld, mExecOptions);
    mLastExecuteMs = GetTickCount64();

    switch (result) {
    case baritone::ExecutionStatus::Running:
        applyTravelFacing();
        break;

    case baritone::ExecutionStatus::Arrived:
        releaseControl("§aarrived");
        mState = State::Arrived;
        break;

    case baritone::ExecutionStatus::NoPlayer:
        releaseControl(nullptr);
        mState = State::Idle;
        break;

    case baritone::ExecutionStatus::Stuck:
    case baritone::ExecutionStatus::OffPath: {
        if (mDebug->mValue)
            LOG_INFO(std::string("executor: ") + mExecutor.getLastFailureReason(), "Baritone");

        // Recovery ladder, each rung at most once per episode:
        //   1. walk straight at the next node for ~3 s (jumping up to < 2 blocks)
        //   2. repath only to the 10th upcoming node and rejoin the old path
        //   3. recalculate the whole path
        {
            const bool progressed = mExecutor.getNodesReached() > mLadderReached;
            mLadderReached = mExecutor.getNodesReached();
            const auto& pathNow = mExecutor.getPath();
            const std::size_t idxNow = mExecutor.getCurrentIndex();
            const bool canDirect = idxNow < pathNow.size() &&
                pathNow[idxNow].movement != baritone::MovementType::Parkour;
            const RecoveryAction step = nextRecoveryStep(mLadder, progressed, canDirect, canShortRepath());
            if (step == RecoveryAction::DirectWalk) {
                if (mDebug->mValue) LOG_INFO("recovery: walking straight at the next node", "Baritone");
                mExecutor.beginDirectRecovery(kDirectRecoveryMs);
                return;
            }
            if (step == RecoveryAction::ShortRepath) {
                if (mDebug->mValue) LOG_INFO("recovery: short repath", "Baritone");
                if (beginShortRepath()) return;
            }
        }
        if (mRecalcs >= kMaxRecalcs) {
            releaseControl("§cstuck — giving up");
            mState = State::Failed;
            return;
        }
        ++mRecalcs;
        mStuckHops = 0;
        say("§epath blocked — recalculating");
        beginSearch();
        break;
    }
    default:
        break;
    }
}

bool Baritone::feetCell(int& x, int& y, int& z) const {
    SDK::ClientInstance* ci = SDK::ClientInstance::get();
    SDK::Actor* lp = ci ? ci->getLocalPlayer() : nullptr;
    Vec3 pos{};
    if (!lp || !SDK::sehGetPos(lp, &pos)) {
        LOG_INFO("feetCell failed: " + describeLocalPlayer(), "Baritone");
        return false;
    }
    x = static_cast<int>(std::floor(pos.x));
    y = static_cast<int>(std::floor(pos.y - 1.62f));   // getPos is the eye position
    z = static_cast<int>(std::floor(pos.z));
    return true;
}

// Click-GUI "buttons": momentary toggles that run once and flip back off.
void Baritone::pollGuiButtons() {
    if (mGuiStop && mGuiStop->mValue) {
        mGuiStop->mValue = false;
        RequestStop();
    }

    if (mGuiHere && mGuiHere->mValue) {
        mGuiHere->mValue = false;
        int x = 0, y = 0, z = 0;
        if (mGuiGoal && feetCell(x, y, z))
            mGuiGoal->mValue = std::to_string(x) + " " + std::to_string(y) + " " + std::to_string(z);
        else
#ifdef SUNSTEAD_BARITONE_ONLY
            say("§cCould not read your position. Open and close chat once, then retry.");
#else
            say("§cCould not read your position.");
#endif
    }

    if (!mGuiGo || !mGuiGo->mValue) return;
    mGuiGo->mValue = false;
    if (!mGuiGoal) return;
    LOG_INFO("GUI: Go pressed, goal=\"" + mGuiGoal->mValue + "\"", "Baritone");

    std::vector<std::string> tok;
    {
        std::string cur;
        for (const char c : mGuiGoal->mValue) {
            if (c == ' ' || c == ',' || c == '\t') {
                if (!cur.empty()) { tok.push_back(cur); cur.clear(); }
            } else {
                cur += c;
            }
        }
        if (!cur.empty()) tok.push_back(cur);
    }

    int px = 0, py = 0, pz = 0;
    const bool havePos = feetCell(px, py, pz);
    const auto coord = [&](const std::string& s, int base, int* out) -> bool {
        if (s.empty()) return false;
        if (s[0] == '~') {
            if (!havePos) return false;
            if (s.size() == 1) { *out = base; return true; }
            char* end = nullptr;
            const long v = std::strtol(s.c_str() + 1, &end, 10);
            if (!end || *end != '\0') return false;
            *out = base + static_cast<int>(v);
            return true;
        }
        char* end = nullptr;
        const long v = std::strtol(s.c_str(), &end, 10);
        if (!end || *end != '\0') return false;
        *out = static_cast<int>(v);
        return true;
    };

    int gx = px, gy = py, gz = pz;
    bool ok = false;
    bool autoY = false;
    if (tok.size() == 3) {
        ok = coord(tok[0], px, &gx) && coord(tok[1], py, &gy) && coord(tok[2], pz, &gz);
    } else if (tok.size() == 2) {   // x z: the height comes from the ground in that column
        ok = coord(tok[0], px, &gx) && coord(tok[1], pz, &gz);
        autoY = true;
    }
    if (!ok) {
        say("§cGoal must be x y z (or x z). Use ~ for relative.");
        return;
    }

    std::string why;
    const bool started = autoY ? RequestGotoColumn(gx, gz, &why) : RequestGoto(gx, gy, gz, &why);
    if (!started) {
        say("§cCould not start: " + why);
        return;
    }
    if (autoY)
        say("§7Pathing to §b" + std::to_string(gx) + " " + std::to_string(gz) + "§7 (finding the ground)");
    else
        say("§7Pathing to §b" + std::to_string(gx) + " " + std::to_string(gy) + " " + std::to_string(gz));
}

void Baritone::OnUpdate() {
    pollGuiButtons();

    // Requests are honoured even while disabled so `.goto` can enable us.
    if (s_haveRequest.exchange(false)) {
        if (s_reqStop.exchange(false)) {
            releaseControl("§fstopped");
            clearAll();
            return;
        }
        mPendingGoal = baritone::BlockPos(s_reqX.load(), s_reqY.load(), s_reqZ.load());
        mPendingAutoY = s_reqAutoY.exchange(false);
        mColumnFallback.clear();
        mPendingRequest = true;
    }

    if (!IsEnabled()) {
        if (mState == State::Executing)
            releaseControl(nullptr);
        return;
    }

    if (mPendingRequest) {
        mPendingRequest = false;
        mRecalcs = 0;
        mStuckHops = 0;
        mLadder = 0;
        mLadderReached = mExecutor.getNodesReached();
        beginSearch();
        if (mState == State::Searching) {
            char b[96];
            std::snprintf(b, sizeof(b), "§7[§bBaritone§7] §fpathing to §b%d %d %d",
                          mGoalPos.x, mGoalPos.y, mGoalPos.z);
            say(b);
        }
    }

    switch (mState) {
    case State::Searching:
        stepSearch();
        break;
    case State::Executing:
        stepExecute();
        break;
    default:
        if (mState == State::Executing)
            releaseControl(nullptr);
        break;
    }
}

// The per-frame OnUpdate stalls while a screen is open; re-run the executor
// from the render tick when that happens, exactly like the reference client.
void Baritone::OnTick() {
    if (!IsEnabled() || mState != State::Executing) return;
    const unsigned long long now = GetTickCount64();
    if (mLastExecuteMs == 0 || now - mLastExecuteMs > kExecuteStaleMs)
        stepExecute();
}

void Baritone::OnRender() {
    if (!IsEnabled() || !mRenderPath->mValue) return;
    if (mState != State::Executing && mState != State::Searching) return;

    SDK::ClientInstance* ci = SDK::ClientInstance::get();
    if (!ci) return;

    float mvp[16];
    Vec3 origin{};
    if (!acquireCameraMVP(ci, mvp, origin)) return;

    const auto& path = mExecutor.getPath();
    const std::size_t from = mExecutor.getCurrentIndex();

    const ImVec2 screen = ImRenderUtils::getScreenSize();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const float thickness = mPathWidth->mValue;

    // Remaining path only: the walked part is noise.
    ImVec2 prevScreen{};
    bool havePrev = false;
    for (std::size_t i = from; path.size() >= 2 && i < path.size(); ++i) {
        const Vec3 world{ (float)path[i].pos.x + 0.5f,
                          (float)path[i].pos.y + 0.05f,
                          (float)path[i].pos.z + 0.5f };
        ImVec2 s{};
        if (!worldToScreen(world, mvp, origin, screen, &s)) {
            havePrev = false;
            continue;
        }

        ImColor col = ColorUtils::getThemedColor((float)i * 12.f);
        col.Value.w = 0.9f;

        if (havePrev) dl->AddLine(prevScreen, s, col, thickness);
        if (mRenderNodes->mValue) dl->AddCircleFilled(s, thickness * 1.3f, col, 10);

        prevScreen = s;
        havePrev = true;
    }

    // Goal marker: player-sized wireframe box; disappears on arrival.
    {
        constexpr float kHalfW = 0.3f;
        constexpr float kTall  = 1.8f;
        const float cx = (float)mGoalPos.x + 0.5f;
        const float cz = (float)mGoalPos.z + 0.5f;
        const float y0 = (float)mGoalPos.y + 0.01f;
        const float y1 = y0 + kTall;

        const Vec3 c[8] = {
            { cx - kHalfW, y0, cz - kHalfW }, { cx + kHalfW, y0, cz - kHalfW },
            { cx + kHalfW, y0, cz + kHalfW }, { cx - kHalfW, y0, cz + kHalfW },
            { cx - kHalfW, y1, cz - kHalfW }, { cx + kHalfW, y1, cz - kHalfW },
            { cx + kHalfW, y1, cz + kHalfW }, { cx - kHalfW, y1, cz + kHalfW },
        };
        ImVec2 p[8];
        bool ok[8];
        for (int i = 0; i < 8; ++i)
            ok[i] = worldToScreen(c[i], mvp, origin, screen, &p[i]);

        const ImColor goalCol(0.35f, 1.0f, 0.45f, 0.9f);
        for (int ei = 0; ei < 12; ++ei) {
            const int a = SDK::BoxOverlay::kCubeEdges[ei][0];
            const int b = SDK::BoxOverlay::kCubeEdges[ei][1];
            if (!ok[a] || !ok[b]) continue;
            dl->AddLine(p[a], p[b], goalCol, thickness);
        }
    }
}

#ifdef SUNSTEAD_BARITONE_ONLY
// Used by SDK::Chat::displayClientMessage when the game's chat function is unavailable.
void SunsteadChatToastFallback(const std::string& text) {
    showToast(text, "Sunstead");
}
#endif
