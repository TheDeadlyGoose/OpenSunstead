#pragma once
#include "../Module.h"
#include "../../SDK/Types.h"
#include "Baritone/BaritoneWorld.h"
#include "Baritone/PathExecutor.h"
#include "Baritone/Pathfinder.h"
#include <atomic>
#include <memory>
#include <string>
#include <vector>

class Baritone : public Module {
public:
    Baritone();

    void OnEnable() override;
    void OnDisable() override;
    void OnUpdate() override;
    void OnTick() override;
    void OnRender() override;
    void UpdateSettingsVisibility() override;

    static bool ConsumeSilentMove(float& forward, float& strafe);

    // Chat-command entry points (called from GotoCommand).
    static bool RequestGoto(int x, int y, int z, std::string* why);
    static void RequestStop();
    // Like RequestGoto, but the height is found from the ground at (x, z).
    static bool RequestGotoColumn(int x, int z, std::string* why);
    static std::string StatusLine();

private:
    template <typename T, typename... Args>
    T* add(Args&&... args) {
        T* s = new T(std::forward<Args>(args)...);
        AddSetting(s);
        return s;
    }

    void beginSearch();
    void stepSearch();
    void stepExecute();
    void applyTravelFacing();
    void releaseControl(const char* message);
    void clearAll();
    void say(const std::string& msg) const;
    void pollGuiButtons();
    bool canShortRepath() const;
    bool beginShortRepath();
    bool startCell(baritone::BlockPos& out) const;
    bool feetCell(int& x, int& y, int& z) const;

    // settings
    BoolSetting*   mRenderPath    = nullptr;
    NumberSetting* mPathWidth     = nullptr;
    BoolSetting*   mRenderNodes   = nullptr;
    NumberSetting* mMaxNodes      = nullptr;
    NumberSetting* mMaxFall       = nullptr;
    BoolSetting*   mAllowHighDrops = nullptr;
    BoolSetting*   mUseWater      = nullptr;
    BoolSetting*   mAllowDiagonal = nullptr;
    BoolSetting*   mAllowParkour  = nullptr;
    BoolSetting*   mAllowSprint   = nullptr;
    BoolSetting*   mFaceTravel    = nullptr;
    BoolSetting*   mNotify        = nullptr;
    BoolSetting*   mToast         = nullptr;

    // Click-GUI controls: momentary toggles act as buttons (run once, flip back off).
    StringSetting* mGuiGoal       = nullptr;
    BoolSetting*   mGuiHere       = nullptr;
    BoolSetting*   mGuiGo         = nullptr;
    BoolSetting*   mGuiStop       = nullptr;

    // Recovery ladder (one rung per failure with no progress): direct walk, short repath,
    // full repath. Real progress (a node reached) starts a fresh ladder.
    int                             mLadder        = 0;
    std::size_t                     mLadderReached = 0;
    bool                            mShortSearch   = false;
    std::vector<baritone::PathNode> mShortTail;
    BoolSetting*   mDebug         = nullptr;

    enum class State { Idle, Searching, Executing, Failed, Arrived };

    baritone::Pathfinder mPathfinder;
    baritone::PathExecutor mExecutor;
    std::unique_ptr<baritone::BlockSourceWorld> mWorld;
    std::shared_ptr<baritone::Goal> mGoal;
    baritone::PathOptions mOptions;
    baritone::ExecutionOptions mExecOptions;

    baritone::BlockPos mGoalPos{};
    State mState = State::Idle;
    bool mPendingRequest = false;
    baritone::BlockPos mPendingGoal{};
    bool mPendingAutoY = false;          // goal height still to be found from the ground
    std::vector<int> mColumnFallback;    // lower standing cells to try if the chosen one is unreachable
    std::vector<int> columnStandCandidates(int x, int z) const;
    int mRecalcs = 0;
    int mStuckHops = 0;
    unsigned long long mLastExecuteMs = 0;

    static std::atomic<bool>  s_silentActive;
    static std::atomic<float> s_silentFwd;
    static std::atomic<float> s_silentStrafe;

    static std::atomic<bool> s_haveRequest;
    static std::atomic<int>  s_reqX, s_reqY, s_reqZ;
    static std::atomic<bool> s_reqStop;
    static std::atomic<bool> s_reqAutoY;
};
