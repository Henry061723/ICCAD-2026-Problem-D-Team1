#include "stage2.hpp"
#include <cmath>
#include <iomanip>
#include <iostream>
#include <stdexcept>

// 輔助函式：把命令列字串轉成非負數，轉失敗或為負數就直接丟錯
double numeric(const std::string& s) {
    std::size_t end = 0;
    double v = std::stod(s, &end);
    if (end != s.size() || !std::isfinite(v) || v < 0) {
        throw std::runtime_error("invalid option number: " + s);
    }
    return v;
}

int main(int argc, char** argv) {
    const auto start = Clock::now();

    // ---------------------------------------------------------
    // 1. 檢查基本參數數量（至少要給 測資資料夾 與 輸出檔路徑）
    // ---------------------------------------------------------
    if (argc < 3) {
        std::cerr << "Usage: cadd0000 CASE_DIR OUTPUT "
                     "[--alpha .4 --beta .3 --gamma .3] [--seconds 540] "
                     "[--max-trials 20000] [--passes 8] [--max-insertions 1000] "
                     "[--fixed-area 0] [--no-opt] [--check MODIFIED_TREE]\n";
        return 2;
    }

    try {
        // ---------------------------------------------------------
        // 2. 解析命令列選項（權重、時間上限、測試模式等）
        // ---------------------------------------------------------
        Options o;
        std::filesystem::path dir = argv[1];
        std::filesystem::path output = argv[2];
        std::filesystem::path check;

        for (int i = 3; i < argc; ++i) {
            std::string key = argv[i];

            if (key == "--no-opt") {
                o.optimize = false;
                continue;
            }
            if (i + 1 == argc) {
                throw std::runtime_error("missing option value: " + key);
            }

            std::string value = argv[++i];
            if (key == "--check") {
                check = value;
                continue;
            }

            double v = numeric(value);
            if (key == "--alpha") {
                o.alpha = v;
            } else if (key == "--beta") {
                o.beta = v;
            } else if (key == "--gamma") {
                o.gamma = v;
            } else if (key == "--seconds") {
                o.seconds = v;
            } else if (key == "--fixed-area") {
                o.fixedArea = v;
            } else if (key == "--max-trials" || key == "--max-insertions" || key == "--passes") {
                if (v != std::floor(v) || v > 1000000000) {
                    throw std::runtime_error("invalid integer limit");
                }
                if (key == "--passes") {
                    o.passes = static_cast<int>(v);
                } else if (key == "--max-trials") {
                    o.maxTrials = static_cast<std::size_t>(v);
                } else {
                    o.maxInsertions = static_cast<std::size_t>(v);
                }
            } else {
                throw std::runtime_error("unknown option: " + key);
            }
        }

        // ---------------------------------------------------------
        // 3. 參數防呆檢查（權重總和=1、時間<=570秒、不可覆蓋輸入檔）
        // ---------------------------------------------------------
        if (o.alpha <= 0 || o.beta <= 0 || o.gamma <= 0 ||
            o.alpha >= 1 || o.beta >= 1 || o.gamma >= 1 ||
            std::abs(o.alpha + o.beta + o.gamma - 1) > 1e-9) {
            throw std::runtime_error("weights must be positive, below 1, and sum to 1");
        }
        if (o.seconds > 570) {
            throw std::runtime_error("seconds must be <=570 to reserve I/O time");
        }

        const std::filesystem::path csv = output.string() + ".metrics.csv";
        for (const auto* name : {"buf.lib", "clk_tree.structure", "SS_delay.rpt", "FF_delay.rpt"}) {
            for (const auto& dest : {output, csv}) {
                if (std::filesystem::weakly_canonical(dir / name) == std::filesystem::weakly_canonical(dest) ||
                    (std::filesystem::exists(dest) && std::filesystem::equivalent(dir / name, dest))) {
                    throw std::runtime_error("output must not overwrite an input file");
                }
            }
        }

        // ---------------------------------------------------------
        // 4. 讀入原始電路並計算起始基準分數 (base)
        // ---------------------------------------------------------
        Design original = loadDesign(dir);
        auto base = evaluate(original, o.fixedArea);

        // 若有帶 --check 就載入指定檔案來驗證，否則複製一份 original 準備優化
        Design d = check.empty() ? original : loadDesignWithTree(dir, check);

        // ---------------------------------------------------------
        // 5. 執行核心優化 (optimize)
        // ---------------------------------------------------------
        SearchStats stats;
        if (!check.empty()) {
            stats.stop = "check only";
        } else if (o.optimize) {
            stats = optimize(d, base, o, start);
        } else {
            stats.stop = "optimization disabled";
        }

        // ---------------------------------------------------------
        // 6. 最終合法性檢查 (checkLegal) 與計算優化後分數
        // ---------------------------------------------------------
        checkLegal(original, d);  // 若不合法會 throw，直接跳到最底下的 catch 印 ERROR 並結束
        auto now = evaluate(d, o.fixedArea);
        auto s = score(base, now, o);

        // ---------------------------------------------------------
        // 7. 寫出結果樹與 metrics.csv（--check 模式不寫檔）
        // ---------------------------------------------------------
        if (check.empty()) {
            writeTree(d.tree, output);
        }
        double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
        if (check.empty()) {
            writeMetrics(csv, base, now, s, elapsed, stats, o);
        }
        elapsed = std::chrono::duration<double>(Clock::now() - start).count();

        // ---------------------------------------------------------
        // 8. 印出終端機報表與檢查 600 秒超時
        // ---------------------------------------------------------
        std::cout << std::fixed << std::setprecision(9);
        std::cout << "phase         Setup_WNS      Setup_TNS      Hold_WNS       Hold_TNS       Area\n";

        auto print = [&](const char* phase, const Evaluation& e) {
            std::cout << std::left
                      << std::setw(14) << phase
                      << std::setw(15) << e.metrics[0].wns
                      << std::setw(15) << e.metrics[0].tns
                      << std::setw(15) << e.metrics[1].wns
                      << std::setw(15) << e.metrics[1].tns
                      << e.area << '\n';
        };

        print("original", base);
        print("optimized", now);
        std::cout << "Score=" << s.value
                  << " spec_score_defined=" << s.specDefined
                  << " legal=1 positive_score=" << (s.value > 0) << '\n';
        std::cout << "elapsed_seconds=" << elapsed
                  << " trials=" << stats.trials
                  << " resizes=" << stats.resized
                  << " insertions=" << stats.inserted
                  << " stop=" << stats.stop << '\n';
        std::cout << "Area = buffer area + fixed_area (" << o.fixedArea << ").\n";

        if (!s.specDefined) {
            std::cout << "NOTICE: zero original timing denominator; Score uses LOCAL zero policy, not a defined SPEC score.\n";
        }
        if (s.value <= 0) {
            std::cout << "NOTICE: legal result but positive-score goal NOT met.\n";
        }
        if (elapsed >= 600) {
            std::cerr << "ERROR: 600-second limit exceeded\n";
            return 3;
        }

    } catch (const std::exception& e) {
        // 所有 throw（包含 parser 讀檔錯誤、validate、checkLegal）最後都會掉來這裡
        std::cerr << "ERROR: " << e.what() << '\n';
        return 1;
    }
}