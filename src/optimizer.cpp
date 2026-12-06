#include "stage2.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

struct Incident {
    int pathIdx;
    int otherSink;
    int8_t sign; // +1: slack' = slack + delta_k; -1: slack' = slack - delta_k
};

struct CornerSummary {
    std::vector<double> posSlacks;
    std::vector<double> posPref;
    std::vector<double> negSlacks;
    std::vector<double> negPref;
    double unaffectedTns = 0.0;
    double unaffectedWns = 0.0;
    std::size_t unaffectedViol = 0;
    std::size_t oldPosViol = 0;
    std::size_t oldNegViol = 0;
};

class LocalTimingEngine {
public:
    Design& d;
    const Options& o;
    std::array<double, 2> period;
    std::vector<double> cellArea;

    // Euler tour over the original tree; unary insertBuffer preserves sink sets.
    std::vector<int> tin, tout;
    std::vector<std::size_t> sinkBegin, sinkEnd;
    std::vector<int> eulerSinks;

    // Static adjacency from each sink node ID to its non-self-loop incident paths.
    std::array<std::vector<std::vector<Incident>>, 2> sinkInc;

    // Live timing state.
    std::array<std::vector<double>, 2> arrival;
    std::array<std::vector<double>, 2> slacks;
    std::array<std::set<std::pair<double, int>>, 2> negSet;
    Evaluation current;

    // Reusable buffers for prepareNode() to avoid repeated heap allocations.
    std::array<CornerSummary, 2> summary;

    LocalTimingEngine(Design& design, const Options& opt)
        : d(design), o(opt), period{design.reports[0].period, design.reports[1].period} {
        cellArea.resize(d.cells.size());
        for (std::size_t c = 0; c < d.cells.size(); ++c) {
            cellArea[c] = d.cells[c].width * d.cells[c].height;
        }
        buildEulerTour();
        buildSinkIncidence();
        resync();
    }

    void resync() {
        arrival = clockArrival(d);
        for (int k = 0; k < 2; ++k) {
            negSet[k].clear();
            const auto& r = d.reports[k];
            slacks[k].resize(r.paths.size());
            Metrics m;
            for (std::size_t i = 0; i < r.paths.size(); ++i) {
                const auto& p = r.paths[i];
                double skew = arrival[k][p.capture] - arrival[k][p.launch];
                double sl = (k == 0)
                                ? (0.92 * r.period - p.delay + skew)
                                : (p.delay - 0.05 * r.period - skew);
                if (!std::isfinite(sl)) {
                    throw std::runtime_error("slack overflow");
                }
                slacks[k][i] = sl;
                if (sl < 0.0) {
                    m.tns += sl;
                    m.wns = std::min(m.wns, sl);
                    ++m.violations;
                    negSet[k].insert({sl, static_cast<int>(i)});
                }
            }
            if (!std::isfinite(m.tns)) {
                throw std::runtime_error("TNS overflow");
            }
            current.metrics[k] = m;
        }
        current.area = bufferArea(d) + o.fixedArea;
        if (!std::isfinite(current.area) || current.area <= 0.0) {
            throw std::runtime_error("invalid total area");
        }
    }

    void prepareNode(int u) {
        const int uTin = tin[u];
        const int uTout = tout[u];
        const std::size_t sBeg = sinkBegin[u];
        const std::size_t sEnd = sinkEnd[u];
        const std::size_t totalSinks = eulerSinks.size();
        const std::size_t inCount = sEnd - sBeg;
        const bool useInside = (inCount <= totalSinks - inCount);

        for (int k = 0; k < 2; ++k) {
            auto& cs = summary[k];
            cs.posSlacks.clear();
            cs.negSlacks.clear();
            double oldPosTns = 0.0;
            double oldNegTns = 0.0;
            std::size_t oldPosViol = 0;
            std::size_t oldNegViol = 0;

            auto scanRange = [&](std::size_t from, std::size_t to, bool wantOtherInside, int8_t signFlip) {
                for (std::size_t idx = from; idx < to; ++idx) {
                    int s = eulerSinks[idx];
                    for (const auto& inc : sinkInc[k][s]) {
                        bool otherIn = (uTin <= tin[inc.otherSink] && tin[inc.otherSink] <= uTout);
                        if (otherIn != wantOtherInside) continue;
                        double sl = slacks[k][inc.pathIdx];
                        int8_t effSign = static_cast<int8_t>(inc.sign * signFlip);
                        if (effSign > 0) {
                            cs.posSlacks.push_back(sl);
                            if (sl < 0.0) {
                                oldPosTns += sl;
                                ++oldPosViol;
                            }
                        } else {
                            cs.negSlacks.push_back(sl);
                            if (sl < 0.0) {
                                oldNegTns += sl;
                                ++oldNegViol;
                            }
                        }
                    }
                }
            };

            if (useInside) {
                scanRange(sBeg, sEnd, false, +1);
            } else {
                scanRange(0, sBeg, true, -1);
                scanRange(sEnd, totalSinks, true, -1);
            }

            std::sort(cs.posSlacks.begin(), cs.posSlacks.end());
            cs.posPref.resize(cs.posSlacks.size() + 1);
            cs.posPref[0] = 0.0;
            for (std::size_t i = 0; i < cs.posSlacks.size(); ++i) {
                cs.posPref[i + 1] = cs.posPref[i] + cs.posSlacks[i];
            }

            std::sort(cs.negSlacks.begin(), cs.negSlacks.end());
            cs.negPref.resize(cs.negSlacks.size() + 1);
            cs.negPref[0] = 0.0;
            for (std::size_t i = 0; i < cs.negSlacks.size(); ++i) {
                cs.negPref[i + 1] = cs.negPref[i] + cs.negSlacks[i];
            }

            cs.oldPosViol = oldPosViol;
            cs.oldNegViol = oldNegViol;
            const std::size_t crossViol = oldPosViol + oldNegViol;
            cs.unaffectedViol = (current.metrics[k].violations > crossViol)
                                    ? (current.metrics[k].violations - crossViol)
                                    : 0;

            if (cs.unaffectedViol == 0) {
                cs.unaffectedTns = 0.0;
                cs.unaffectedWns = 0.0;
            } else {
                cs.unaffectedTns = current.metrics[k].tns - oldPosTns - oldNegTns;
                if (cs.unaffectedTns > 0.0) cs.unaffectedTns = 0.0;
                cs.unaffectedWns = 0.0;
                for (const auto& entry : negSet[k]) {
                    const auto& p = d.reports[k].paths[entry.second];
                    bool inL = (uTin <= tin[p.launch] && tin[p.launch] <= uTout);
                    bool inC = (uTin <= tin[p.capture] && tin[p.capture] <= uTout);
                    if (inL != inC) continue;
                    cs.unaffectedWns = entry.first;
                    break;
                }
            }
        }
    }

    Evaluation evalDelta(double d0, double d1, double dArea) const {
        Evaluation e;
        e.area = current.area + dArea;
        const double deltas[2] = {d0, d1};

        for (int k = 0; k < 2; ++k) {
            const auto& cs = summary[k];
            const double delta = deltas[k];

            auto itPos = std::lower_bound(cs.posSlacks.begin(), cs.posSlacks.end(), -delta);
            const std::size_t cntPos = static_cast<std::size_t>(itPos - cs.posSlacks.begin());
            const double newPosTns = (cntPos > 0)
                                         ? (cs.posPref[cntPos] + static_cast<double>(cntPos) * delta)
                                         : 0.0;
            const double newPosWns = (cntPos > 0) ? std::min(0.0, cs.posSlacks[0] + delta) : 0.0;

            auto itNeg = std::lower_bound(cs.negSlacks.begin(), cs.negSlacks.end(), delta);
            const std::size_t cntNeg = static_cast<std::size_t>(itNeg - cs.negSlacks.begin());
            const double newNegTns = (cntNeg > 0)
                                         ? (cs.negPref[cntNeg] - static_cast<double>(cntNeg) * delta)
                                         : 0.0;
            const double newNegWns = (cntNeg > 0) ? std::min(0.0, cs.negSlacks[0] - delta) : 0.0;

            const std::size_t totalViol = cs.unaffectedViol + cntPos + cntNeg;
            e.metrics[k].violations = totalViol;
            if (totalViol == 0) {
                e.metrics[k].tns = 0.0;
                e.metrics[k].wns = 0.0;
            } else {
                double tns = cs.unaffectedTns + newPosTns + newNegTns;
                if (tns > 0.0) tns = 0.0;
                e.metrics[k].tns = tns;
                e.metrics[k].wns = std::min(cs.unaffectedWns, std::min(newPosWns, newNegWns));
            }
        }
        return e;
    }

    void applyShift(int u, double d0, double d1, double dArea) {
        const int uTin = tin[u];
        const int uTout = tout[u];
        const std::size_t sBeg = sinkBegin[u];
        const std::size_t sEnd = sinkEnd[u];
        const std::size_t totalSinks = eulerSinks.size();
        const std::size_t inCount = sEnd - sBeg;
        const bool useInside = (inCount <= totalSinks - inCount);
        const double deltas[2] = {d0, d1};

        for (int k = 0; k < 2; ++k) {
            if (deltas[k] == 0.0) continue;
            for (std::size_t idx = sBeg; idx < sEnd; ++idx) {
                arrival[k][eulerSinks[idx]] += deltas[k];
            }
        }

        for (int k = 0; k < 2; ++k) {
            if (deltas[k] == 0.0) continue;
            double oldCrossTns = 0.0;
            double newCrossTns = 0.0;
            std::size_t oldCrossViol = 0;
            std::size_t newCrossViol = 0;

            auto updateRange = [&](std::size_t from, std::size_t to, bool wantOtherInside) {
                for (std::size_t idx = from; idx < to; ++idx) {
                    int s = eulerSinks[idx];
                    for (const auto& inc : sinkInc[k][s]) {
                        bool otherIn = (uTin <= tin[inc.otherSink] && tin[inc.otherSink] <= uTout);
                        if (otherIn != wantOtherInside) continue;
                        int pIdx = inc.pathIdx;
                        double oldSl = slacks[k][pIdx];
                        const auto& p = d.reports[k].paths[pIdx];
                        double skew = arrival[k][p.capture] - arrival[k][p.launch];
                        double newSl = (k == 0)
                                           ? (0.92 * period[0] - p.delay + skew)
                                           : (p.delay - 0.05 * period[1] - skew);
                        if (!std::isfinite(newSl)) {
                            throw std::runtime_error("slack overflow");
                        }

                        if (oldSl < 0.0) {
                            oldCrossTns += oldSl;
                            ++oldCrossViol;
                            negSet[k].erase({oldSl, pIdx});
                        }
                        slacks[k][pIdx] = newSl;
                        if (newSl < 0.0) {
                            newCrossTns += newSl;
                            ++newCrossViol;
                            negSet[k].insert({newSl, pIdx});
                        }
                    }
                }
            };

            if (useInside) {
                updateRange(sBeg, sEnd, false);
            } else {
                updateRange(0, sBeg, true);
                updateRange(sEnd, totalSinks, true);
            }

            const std::size_t unViol = (current.metrics[k].violations > oldCrossViol)
                                           ? (current.metrics[k].violations - oldCrossViol)
                                           : 0;
            current.metrics[k].violations = unViol + newCrossViol;
            if (current.metrics[k].violations == 0) {
                current.metrics[k].tns = 0.0;
                current.metrics[k].wns = 0.0;
            } else {
                double unTns = (unViol == 0) ? 0.0 : (current.metrics[k].tns - oldCrossTns);
                if (unTns > 0.0) unTns = 0.0;
                current.metrics[k].tns = unTns + newCrossTns;
                if (current.metrics[k].tns > 0.0) current.metrics[k].tns = 0.0;
                current.metrics[k].wns = negSet[k].empty() ? 0.0 : negSet[k].begin()->first;
            }
        }
        current.area += dArea;
    }

    void onInsertedBuffer(int child) {
        tin.push_back(tin[child]);
        tout.push_back(tout[child]);
        sinkBegin.push_back(sinkBegin[child]);
        sinkEnd.push_back(sinkEnd[child]);
        arrival[0].push_back(arrival[0][child]);
        arrival[1].push_back(arrival[1][child]);
    }

    void undoInsertedMeta() {
        tin.pop_back();
        tout.pop_back();
        sinkBegin.pop_back();
        sinkEnd.pop_back();
        arrival[0].pop_back();
        arrival[1].pop_back();
    }

private:
    void buildEulerTour() {
        const std::size_t nNodes = d.tree.nodes.size();
        tin.assign(nNodes, 0);
        tout.assign(nNodes, 0);
        sinkBegin.assign(nNodes, 0);
        sinkEnd.assign(nNodes, 0);
        eulerSinks.clear();
        eulerSinks.reserve(nNodes);

        struct Frame {
            int id;
            std::size_t nextChild;
        };
        std::vector<Frame> st;
        st.reserve(nNodes);
        int timer = 0;
        tin[0] = ++timer;
        sinkBegin[0] = 0;
        st.push_back({0, 0});

        while (!st.empty()) {
            const int id = st.back().id;
            std::size_t& nextIdx = st.back().nextChild;
            const auto& children = d.tree.nodes[id].children;
            if (nextIdx < children.size()) {
                int ch = children[nextIdx++];
                tin[ch] = ++timer;
                sinkBegin[ch] = eulerSinks.size();
                if (d.tree.nodes[ch].kind == Kind::Sink) {
                    eulerSinks.push_back(ch);
                    tout[ch] = timer;
                    sinkEnd[ch] = eulerSinks.size();
                } else {
                    st.push_back({ch, 0});
                }
            } else {
                tout[id] = timer;
                sinkEnd[id] = eulerSinks.size();
                st.pop_back();
            }
        }
    }

    void buildSinkIncidence() {
        const std::size_t nNodes = d.tree.nodes.size();
        for (int k = 0; k < 2; ++k) {
            sinkInc[k].assign(nNodes, {});
            const auto& paths = d.reports[k].paths;
            for (std::size_t i = 0; i < paths.size(); ++i) {
                const auto& p = paths[i];
                if (p.launch == p.capture) continue; // Self-loop skew is identically 0.
                const int pIdx = static_cast<int>(i);
                const int8_t capSign = (k == 0) ? +1 : -1;
                const int8_t lauSign = (k == 0) ? -1 : +1;
                sinkInc[k][p.capture].push_back({pIdx, p.launch, capSign});
                sinkInc[k][p.launch].push_back({pIdx, p.capture, lauSign});
            }
        }
    }
};

} // namespace

SearchStats optimize(Design& d, const Evaluation& base, const Options& o, Clock::time_point start) {
    SearchStats st;
    LocalTimingEngine engine(d, o);
    double best = score(base, engine.current, o).value;

    std::size_t clockCheckTick = 0;
    auto checkExpired = [&](bool forceClockCheck) {
        if (st.trials >= o.maxTrials) {
            st.stop = "trial limit";
            return true;
        }
        if (forceClockCheck || (++clockCheckTick & 255U) == 0) {
            if (std::chrono::duration<double>(Clock::now() - start).count() >= o.seconds) {
                st.stop = "time budget";
                return true;
            }
        }
        return false;
    };

    const int numCells = static_cast<int>(d.cells.size());

    for (int pass = 0; pass < o.passes; ++pass) {
        if (pass > 0) {
            engine.resync();
            best = score(base, engine.current, o).value;
        }

        bool changed = false;
        const int size = static_cast<int>(d.tree.nodes.size());

        // ---------------------------------------------------------
        // Phase 1: Buffer Resizing (Local Incremental Evaluation)
        // ---------------------------------------------------------
        for (int id = 1; id < size; ++id) {
            if (d.tree.nodes[id].kind != Kind::Buffer) continue;
            if (checkExpired(true)) return st;

            const int oldCell = d.tree.nodes[id].cell;
            const std::size_t fanout = d.tree.nodes[id].children.size();
            if (fanout == 0) continue;

            engine.prepareNode(id);

            const double oldD0 = d.cells[oldCell].delay[0][fanout - 1];
            const double oldD1 = d.cells[oldCell].delay[1][fanout - 1];
            const double oldArea = engine.cellArea[oldCell];

            int bestCell = -1;
            double bestCandScore = best;
            double bestD0 = 0.0, bestD1 = 0.0, bestDArea = 0.0;

            for (int c = 0; c < numCells; ++c) {
                if (c == oldCell) continue;
                if (fanout > d.cells[c].delay[0].size() || fanout > d.cells[c].delay[1].size()) continue;
                if (checkExpired(false)) return st;

                ++st.trials;
                const double d0 = d.cells[c].delay[0][fanout - 1] - oldD0;
                const double d1 = d.cells[c].delay[1][fanout - 1] - oldD1;
                const double dArea = engine.cellArea[c] - oldArea;

                Evaluation cand = engine.evalDelta(d0, d1, dArea);
                if (!preservesCleanCorners(base, cand)) continue;
                double val = score(base, cand, o).value;
                if (std::isfinite(val) && val > bestCandScore + 1e-12) {
                    bestCandScore = val;
                    bestCell = c;
                    bestD0 = d0;
                    bestD1 = d1;
                    bestDArea = dArea;
                }
            }

            if (bestCell != -1) {
                resizeBuffer(d, id, bestCell);
                engine.applyShift(id, bestD0, bestD1, bestDArea);
                double exactVal = score(base, engine.current, o).value;
                if (preservesCleanCorners(base, engine.current) && std::isfinite(exactVal) && exactVal > best + 1e-12) {
                    best = exactVal;
                    ++st.resized;
                    changed = true;
                } else {
                    // Safety rollback if 1-ULP rounding invalidated a borderline move.
                    engine.applyShift(id, -bestD0, -bestD1, -bestDArea);
                    resizeBuffer(d, id, oldCell);
                }
            }
        }

        // ---------------------------------------------------------
        // Phase 2: Buffer Insertion (Local Incremental Evaluation)
        // ---------------------------------------------------------
        std::vector<int> edges;
        edges.reserve(size);
        std::vector<uint8_t> seen(d.tree.nodes.size(), 0);
        auto addEdge = [&](int id) {
            if (id > 0 && !seen[id]) {
                seen[id] = 1;
                edges.push_back(id);
            }
        };

        // Prioritize worst-violation endpoints first, then remaining tree edges.
        for (int k = 0; k < 2; ++k) {
            for (const auto& entry : engine.negSet[k]) {
                const auto& p = d.reports[k].paths[entry.second];
                addEdge(k == 0 ? p.capture : p.launch);
            }
        }
        for (int id = 1; id < size; ++id) addEdge(id);

        for (int child : edges) {
            if (st.inserted >= o.maxInsertions) break;
            if (checkExpired(true)) return st;

            engine.prepareNode(child);

            // Lossless algebraic pruning: insertion adds non-negative delay and positive area,
            // so it can only improve score if at least one crossing path with positive sensitivity is negative.
            if (engine.summary[0].oldPosViol == 0 && engine.summary[1].oldPosViol == 0) {
                continue;
            }

            int bestCell = -1;
            double bestCandScore = best;
            double bestD0 = 0.0, bestD1 = 0.0, bestDArea = 0.0;

            for (int c = 0; c < numCells; ++c) {
                if (d.cells[c].delay[0].empty() || d.cells[c].delay[1].empty()) continue;
                if (checkExpired(false)) return st;

                ++st.trials;
                const double d0 = d.cells[c].delay[0][0];
                const double d1 = d.cells[c].delay[1][0];
                const double dArea = engine.cellArea[c];

                Evaluation cand = engine.evalDelta(d0, d1, dArea);
                if (!preservesCleanCorners(base, cand)) continue;
                double val = score(base, cand, o).value;
                if (std::isfinite(val) && val > bestCandScore + 1e-12) {
                    bestCandScore = val;
                    bestCell = c;
                    bestD0 = d0;
                    bestD1 = d1;
                    bestDArea = dArea;
                }
            }

            if (bestCell != -1) {
                int newId = insertBuffer(d, child, bestCell);
                engine.onInsertedBuffer(child);
                engine.applyShift(child, bestD0, bestD1, bestDArea);
                double exactVal = score(base, engine.current, o).value;
                if (preservesCleanCorners(base, engine.current) && std::isfinite(exactVal) && exactVal > best + 1e-12) {
                    best = exactVal;
                    ++st.inserted;
                    changed = true;
                } else {
                    engine.applyShift(child, -bestD0, -bestD1, -bestDArea);
                    engine.undoInsertedMeta();
                    undoInsertion(d, newId);
                }
            }
        }

        if (!changed) return st;
    }

    st.stop = "pass limit";
    return st;
}