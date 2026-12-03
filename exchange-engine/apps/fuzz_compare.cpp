#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "lob/engine/matching_engine.hpp"
#include "lob/testing/l2_rebuilder.hpp"
#include "lob/testing/recording_listener.hpp"
#include "lob/testing/reference_engine.hpp"

namespace {

using namespace lob;
using namespace lob::testing;

const SymbolConfig kSymA{1, "A", 1, 1};
const SymbolConfig kSymB{2, "B", 5, 10};
constexpr SymbolId kUnknownSym = 3;

std::uint64_t zero_clock() { return 0; }

// 把请求写成 file_driver 的指令格式，便于重放。
std::string to_command(const Request& req) {
    auto name = [](SymbolId s) { return s == 1 ? std::string("A") : s == 2 ? "B" : "UNKNOWN"; };
    std::ostringstream os;
    if (const auto* n = std::get_if<NewOrder>(&req)) {
        os << "NEW " << name(n->symbol) << ' ' << n->id << ' ' << to_string(n->side) << ' ';
        if (n->type == OrderType::Limit) {
            os << "LIMIT " << n->price << ' ';
        } else {
            os << "MARKET ";
        }
        os << n->qty << ' ' << to_string(n->tif);
    } else if (const auto* c = std::get_if<CancelOrder>(&req)) {
        os << "CANCEL " << name(c->symbol) << ' ' << c->id;
    } else {
        const auto& m = std::get<ModifyOrder>(req);
        os << "MODIFY " << name(m.symbol) << ' ' << m.id << ' ' << m.new_price << ' ' << m.new_qty;
    }
    return os.str();
}

// 把 engine 的事件整理成可以和 ref 比较的格式
// 把 seq = ts_ns = 0
// 三种事件: Trade, ExecReport, BookUpdate; 此处会过滤 BookUpdate
std::vector<ReferenceEngine::Out> strip(const std::vector<Event>& evs) {
    std::vector<ReferenceEngine::Out> out;
    for (const Event& ev : evs) {
        if (const auto* t = std::get_if<Trade>(&ev)) {
            Trade copy = *t;
            copy.seq = 0;
            copy.ts_ns = 0;
            out.emplace_back(copy);
        } else if (const auto* e = std::get_if<ExecReport>(&ev)) {
            ExecReport copy = *e;
            copy.seq = 0;
            copy.ts_ns = 0;
            out.emplace_back(copy);
        }
    }
    return out;
}

// who: name of engine
void print_out(const char* who, const std::vector<ReferenceEngine::Out>& v) {
    std::cerr << "  " << who << ":\n";
    // 只 print Trade 和 ExecReport
    for (const auto& o : v) {
        if (const auto* trade = std::get_if<Trade>(&o)) {
            std::cerr << "    " << *trade << '\n';
        } else if (const auto* exec = std::get_if<ExecReport>(&o)) {
            std::cerr << "    " << *exec << '\n';
        }
    }
}

class Fuzzer {
public:
    explicit Fuzzer(std::uint64_t seed) 
        : rng_(seed), engine_(rec_, &zero_clock) 
        {
            engine_.add_symbol(kSymA);
            engine_.add_symbol(kSymB);
            ref_.add_symbol(kSymA);
            ref_.add_symbol(kSymB);
        }
    
    // 拿一个 req 对拍一次
    std::string step(const Request& req) {
        rec_.clear(); // 清空上一个 req 触发的 events
        // 两个 engine 处理 同一个 req
        engine_.handle(req);
        const auto want = ref_.handle(req);

        if (!rec_.error().empty()) {
            return "event check: " + rec_.error();
        }

        std::string why;
        if (!engine_.check_invariants(&why)) {
            return "invariant: " + why;
        }

        // event 
        const auto got = strip(rec_.events());
        if (got != want) {
            print_out("MatchingEngine", got);
            print_out("ReferenceEngine", want);
            return "event stream differs";
        }

        // 用原始 BookUpdate 更新重建盘口。
        for (const auto& event : rec_.events()) {
            if (const auto* update = std::get_if<BookUpdate>(&event)) {
                l2_.apply(*update);
            }
        }

        // snapshot
        for (SymbolId s : {kSymA.id, kSymB.id}) {
            const BookSnapshot snap = engine_.book(s)->snapshot();
            if (snap != ref_.snapshot(s)) {
                return "snapshot differs (symbol " + std::to_string(s) + ")";
            }
            if (l2_.bids(s) != L2Rebuilder::project(snap.bids) ||
                l2_.asks(s) != L2Rebuilder::project(snap.asks)) {
                return "L2 rebuilt from BookUpdate differs (symbol " + std::to_string(s) + ")";
            }
        }


        return {};
    }
private:
    std::mt19937_64 rng_;
    RecordingListener rec_;
    MatchingEngine engine_;
    ReferenceEngine ref_;
    L2Rebuilder l2_;
    OrderId next_id_ = 1;
};
}
