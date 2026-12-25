#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "context_scorer.hpp"
#include "symspell.hpp"
#include "vocab.hpp"

struct BenchCase {
    std::string intended;
    std::string typo;
};

struct GuardCase {
    std::string prev2;
    std::string prev1;
    std::string word;
    std::string expected;
};

static std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

static std::vector<BenchCase> load_benchmark(const std::string& path) {
    std::vector<BenchCase> cases;
    std::ifstream file(path);
    if (!file.is_open()) {
        std::cerr << "[Bench] Failed to open: " << path << '\n';
        return cases;
    }

    std::string line;
    while (std::getline(file, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;

        size_t sep = line.find_first_of(" \t");
        if (sep == std::string::npos) continue;

        std::string intended = trim(line.substr(0, sep));
        std::string rest = trim(line.substr(sep + 1));

        std::stringstream ss(rest);
        std::string typo;
        while (std::getline(ss, typo, ',')) {
            typo = trim(typo);
            if (!typo.empty()) {
                cases.push_back(BenchCase{intended, typo});
            }
        }
    }
    return cases;
}

static void run_benchmark(const std::vector<BenchCase>& cases,
                          const ContextScorer& scorer,
                          const SymSpell& spell,
                          const std::string& label) {
    size_t correct = 0;
    long long total_us = 0;
    std::vector<std::string> sample_misses;

    for (const auto& tc : cases) {
        auto s0 = std::chrono::steady_clock::now();
        std::string got = scorer.choose_best(tc.typo, "", "", spell);
        auto s1 = std::chrono::steady_clock::now();
        total_us += std::chrono::duration_cast<std::chrono::microseconds>(s1 - s0).count();

        if (ContextScorer::to_lower(got) == ContextScorer::to_lower(tc.intended)) {
            ++correct;
        } else if (sample_misses.size() < 20) {
            sample_misses.push_back(tc.typo + " -> " + got + " (expected: " + tc.intended + ")");
        }
    }

    const size_t total = cases.size();
    double accuracy = (total > 0) ? (100.0 * static_cast<double>(correct) / total) : 0.0;
    double avg_us = (total > 0) ? (static_cast<double>(total_us) / total) : 0.0;

    std::cout << "=== " << label << " ===\n";
    std::cout << "Accuracy : " << correct << " / " << total
              << " (" << std::fixed << std::setprecision(1) << accuracy << "%)\n";
    std::cout << "Avg time : " << std::fixed << std::setprecision(1) << avg_us << " us/word\n";

    if (!sample_misses.empty()) {
        std::cout << "\nSample misses (up to 20):\n";
        for (const auto& m : sample_misses) {
            std::cout << "  " << m << '\n';
        }
    }
    std::cout << '\n';
}

static void run_context_guards(const ContextScorer& scorer, const SymSpell& spell) {
    const std::vector<GuardCase> guards = {
        {"am", "coming", "form", "from"},
        {"fill", "out", "form", "form"},
        {"", "form", "a", "a"},
        {"", "", "form", "form"},
        {"", "", "hi", "hi"},
        {"", "hi", "there", "there"},
        {"", "", "want", "want"},
        {"", "", "what", "what"},
        {"", "", "didnt", "didn't"},
        {"", "", "doesnt", "doesn't"},
        {"", "", "you'v", "you've"},
        {"", "", "wnat", "want"},
        {"", "", "thne", "then"},
        {"", "", "htem", "them"},
        {"", "", "gogin", "going"},
        {"", "", "jstu", "just"},
        {"", "", "odng", "doing"},
        {"", "", "raelty", "really"}
    };

    std::cout << "=== Context & Guard Checks ===\n";
    for (const auto& g : guards) {
        std::string got = scorer.choose_best(g.word, g.prev1, g.prev2, spell);
        bool ok = (ContextScorer::to_lower(got) == ContextScorer::to_lower(g.expected));
        std::cout << (ok ? "  [OK]   " : "  [FAIL] ")
                  << "[" << g.prev1 << "] " << g.word << " -> " << got
                  << (ok ? "" : " (expected: " + g.expected + ")") << '\n';
    }
    std::cout << '\n';
}

static void run_tuning(const std::vector<BenchCase>& cases,
                       const Vocab& vocab,
                       ContextScorer& scorer,
                       SymSpell& spell) {
    struct CachedCase {
        std::string intended_lower;
        std::string typo_lower;
        std::string contraction;
        bool is_real_word = false;
        uint32_t self_id = 0;
        std::vector<Candidate> cands;
        std::vector<double> lm_scores;
        std::vector<std::string> cand_words;
        std::vector<uint8_t> is_anagram;
    };

    std::vector<CachedCase> cached;
    cached.reserve(cases.size());

    for (const auto& tc : cases) {
        CachedCase cc;
        cc.intended_lower = ContextScorer::to_lower(tc.intended);
        cc.typo_lower = ContextScorer::to_lower(tc.typo);
        cc.contraction = ContextScorer::to_lower(scorer.match_contraction(cc.typo_lower));
        if (cc.contraction.empty()) {
            cc.cands = spell.lookup(cc.typo_lower);
            cc.self_id = vocab.get_id(cc.typo_lower);
            cc.is_real_word = (cc.self_id != 0 && scorer.effective_freq(cc.self_id) > 0);
            if (cc.is_real_word) {
                bool has_self = false;
                for (const auto& c : cc.cands) {
                    if (c.word_id == cc.self_id) {
                        has_self = true;
                        break;
                    }
                }
                if (!has_self) {
                    cc.cands.push_back(Candidate{cc.self_id, 0, 0.0,
                                                 scorer.effective_freq(cc.self_id)});
                }
            }
            for (const auto& c : cc.cands) {
                const std::string& w = vocab.get_word(c.word_id);
                cc.lm_scores.push_back(scorer.stupid_backoff_log_score(0, c.word_id));
                cc.cand_words.push_back(w);
                cc.is_anagram.push_back(
                    (!cc.is_real_word && ContextScorer::is_same_letters(cc.typo_lower, w)) ? 1 : 0);
            }
        }
        cached.push_back(std::move(cc));
    }

    struct Result {
        size_t correct = 0;
        double trans = 0.0;
        double typo_pen = 0.0;
        double anagram = 0.0;
    };

    std::vector<Result> results;
    const std::vector<double> trans_grid = {0.35, 0.45, 0.55, 0.65};
    const std::vector<double> typo_pen_grid = {4.0, 4.5, 5.0, 5.5, 6.0, 6.5, 7.5};
    const std::vector<double> anagram_grid = {0.0, 1.0, 1.5, 2.0, 2.5, 3.0, 3.5};

    for (double tr : trans_grid) {
        EditCosts ec;
        ec.transposition_cost = tr;
        ec.apostrophe_cost = 0.35;

        std::vector<std::vector<double>> costs_cache(cached.size());
        for (size_t i = 0; i < cached.size(); ++i) {
            if (!cached[i].contraction.empty()) continue;
            costs_cache[i].reserve(cached[i].cands.size());
            for (size_t j = 0; j < cached[i].cands.size(); ++j) {
                costs_cache[i].push_back(
                    SymSpell::qwerty_damerau_cost(cached[i].typo_lower,
                                                  cached[i].cand_words[j], ec));
            }
        }

        for (double tp : typo_pen_grid) {
            for (double ab : anagram_grid) {
                size_t correct = 0;
                for (size_t i = 0; i < cached.size(); ++i) {
                    const auto& cc = cached[i];
                    if (!cc.contraction.empty()) {
                        if (cc.contraction == cc.intended_lower) ++correct;
                        continue;
                    }
                    if (cc.cands.empty()) {
                        if (cc.typo_lower == cc.intended_lower) ++correct;
                        continue;
                    }

                    double pen = cc.is_real_word ? 7.5 : tp;
                    double best_score = -1e18;
                    uint32_t best_id = 0;

                    for (size_t j = 0; j < cc.cands.size(); ++j) {
                        uint32_t id = cc.cands[j].word_id;
                        if (id == 0 || cc.cand_words[j].empty()) continue;
                        if (scorer.effective_freq(id) == 0) continue;

                        double score = cc.lm_scores[j] - (pen * costs_cache[i][j]);
                        if (cc.is_anagram[j]) score += ab;

                        if (score > best_score) {
                            best_score = score;
                            best_id = id;
                        }
                    }

                    std::string got = (best_id == 0) ? cc.typo_lower : vocab.get_word(best_id);
                    if (ContextScorer::to_lower(got) == cc.intended_lower) ++correct;
                }
                results.push_back(Result{correct, tr, tp, ab});
            }
        }
    }

    std::sort(results.begin(), results.end(), [](const Result& a, const Result& b) {
        if (a.correct != b.correct) return a.correct > b.correct;
        if (a.anagram != b.anagram) return a.anagram < b.anagram; // Prefer simpler bonus on ties
        return a.typo_pen > b.typo_pen;
    });

    std::cout << "=== Top 10 Parameter Sets (trans x typo_pen x anagram_bonus) ===\n";
    const size_t limit = std::min<size_t>(10, results.size());
    for (size_t i = 0; i < limit; ++i) {
        const auto& r = results[i];
        double pct = 100.0 * static_cast<double>(r.correct) / std::max<size_t>(1, cached.size());
        std::cout << "  " << std::setw(2) << (i + 1) << ". "
                  << r.correct << " / " << cached.size()
                  << " (" << std::fixed << std::setprecision(1) << pct << "%)"
                  << "  trans=" << std::setprecision(2) << r.trans
                  << "  typo_pen=" << std::setprecision(1) << r.typo_pen
                  << "  anagram=" << r.anagram << '\n';
    }
    std::cout << '\n';

    if (!results.empty()) {
        const Result& win = results[0];
        EditCosts best_ec;
        best_ec.transposition_cost = win.trans;
        best_ec.apostrophe_cost = 0.35;
        spell.set_edit_costs(best_ec);

        ScoringParams best_sp;
        best_sp.typo_edit_penalty = win.typo_pen;
        best_sp.real_word_edit_penalty = 7.5;
        best_sp.anagram_bonus = win.anagram;
        scorer.set_scoring_params(best_sp);

        run_benchmark(cases, scorer, spell, "Winner #1 Details");
        run_context_guards(scorer, spell);

        std::cout << "=== Real-Word Override Sweep (Winner #1) ===\n";
        for (double rp : {6.5, 7.5, 8.5, 9.5, 11.0}) {
            best_sp.real_word_edit_penalty = rp;
            scorer.set_scoring_params(best_sp);
            std::cout << "  real_pen=" << std::setw(4) << std::fixed << std::setprecision(1) << rp
                      << "  [coming] form->" << scorer.choose_best("form", "coming", "", spell)
                      << "  [out] form->" << scorer.choose_best("form", "out", "", spell)
                      << "  [] hi->" << scorer.choose_best("hi", "", "", spell) << '\n';
        }
        std::cout << '\n';
    }
}

int main(int argc, char* argv[]) {
    auto t0 = std::chrono::steady_clock::now();

    Vocab vocab;
    if (!vocab.load_unigrams("data/frequency_dictionary_en_82_765.txt")) return 1;

    SymSpell spell;
    spell.build_index(vocab);

    ContextScorer scorer(vocab);
    if (!scorer.load_bigrams("data/frequency_bigramdictionary_en_243_342.txt")) return 1;

    auto t1 = std::chrono::steady_clock::now();
    std::cout << "[Timing] Full startup: "
              << std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count()
              << " ms\n\n";

    std::vector<BenchCase> cases = load_benchmark("data/expanded-spelling-test-profile.txt");

    if (argc > 1 && std::string(argv[1]) == "--tune") {
        run_tuning(cases, vocab, scorer, spell);
        return 0;
    }

    run_benchmark(cases, scorer, spell, "Default Benchmark (expanded-spelling-test-profile.txt)");
    run_context_guards(scorer, spell);

    std::cout << "=== Interactive Mode ===\n"
              << "Type a word or phrase (commands: /reset, /quit)\n> ";

    std::string prev2, prev1, line;
    while (std::getline(std::cin, line)) {
        line = trim(line);
        if (line == "/quit") break;
        if (line == "/reset") {
            prev2.clear();
            prev1.clear();
            std::cout << "[Context cleared]\n> ";
            continue;
        }

        std::stringstream ss(line);
        std::string word;
        while (ss >> word) {
            auto s0 = std::chrono::steady_clock::now();
            std::string fixed = scorer.choose_best(word, prev1, prev2, spell);
            auto s1 = std::chrono::steady_clock::now();
            auto us = std::chrono::duration_cast<std::chrono::microseconds>(s1 - s0).count();

            if (fixed != word) {
                std::cout << word << " -> " << fixed << " (" << us << " us)\n";
            } else {
                std::cout << word << " (ok, " << us << " us)\n";
            }

            prev2 = prev1;
            prev1 = fixed;
        }
        std::cout << "> ";
    }
    return 0;
}
