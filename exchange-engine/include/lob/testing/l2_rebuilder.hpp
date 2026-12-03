#pragma once

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "lob/book/snapshot.hpp"
#include "lob/engine/events.hpp"

namespace lob::testing {

class L2Rebuilder {
public:
    using Levels = std::vector<std::pair<Price, Qty>>;

    void apply(const BookUpdate& update) {
        auto& levels = (update.side == Side::Buy ? bids_ : asks_)[update.symbol];
        if (update.new_total == 0) {
            levels.erase(update.price);
        } else {
            levels[update.price] = update.new_total;
        }
    }

    Levels bids(SymbolId symbol) const {
        auto levels = collect(bids_, symbol);
        std::reverse(levels.begin(), levels.end());
        return levels;
    }

    Levels asks(SymbolId symbol) const {
        return collect(asks_, symbol);
    }

    // 行情只有各档的价格和总量，去掉引擎快照里的订单数。
    static Levels project(const std::vector<LevelView>& snapshot) {
        Levels levels;
        for (const auto& level : snapshot) {
            levels.emplace_back(level.price, level.total_qty);
        }
        return levels;
    }

private:
    using SideMap = std::map<SymbolId, std::map<Price, Qty>>;
    SideMap bids_;
    SideMap asks_;

    static Levels collect(const SideMap& side, SymbolId symbol) {
        const auto it = side.find(symbol);
        if (it == side.end()) return {};
        return Levels(it->second.begin(), it->second.end());
    }
};

}  // namespace lob::testing
