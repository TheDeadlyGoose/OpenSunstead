#pragma once
#include "BaritoneCore.h"

namespace SDK { class BlockSource; }

namespace baritone {

class BlockSourceWorld final : public IWorld {
    SDK::BlockSource* source;
    mutable std::unordered_map<BlockPos, BlockState, SDK::BlockPosHash> cache;

public:
    explicit BlockSourceWorld(SDK::BlockSource* src) : source(src) {}

    // Uncached probe used by the executor, which must see the world as it is
    // right now rather than as it was when the path was planned.
    [[nodiscard]] BlockState getBlock(const BlockPos& pos) const override;
    [[nodiscard]] BlockState getBlockNow(const BlockPos& pos) const;

    // Build limits of this dimension: valid block heights are minY <= y < maxY
    // (overworld -64..320, Nether 0..128). False if they cannot be read.
    [[nodiscard]] bool heightRange(int* minY, int* maxY) const;
};

} // namespace baritone
