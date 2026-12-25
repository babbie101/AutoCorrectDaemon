#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "vocab.hpp"

struct Candidate {
    uint32_t word_id = 0;
    int edit_distance = 0;    // Unweighted Damerau-Levenshtein (0..2)
    double qwerty_cost = 0.0; // Lower = closer on the physical keyboard
    uint64_t frequency = 0;
};

struct EditCosts {
    double transposition_cost = 0.55; // Adjacent letter swap (e.g. teh -> the)
    double apostrophe_cost = 0.35;    // Insert/delete apostrophe (e.g. didnt -> didn't)
    double ins_del_cost = 1.0;        // Insert/delete regular letter
    double sub_base = 0.25;
    double sub_slope = 0.30;
};

class SymSpell {
public:
    static constexpr int MAX_EDIT_DISTANCE = 2;
    static constexpr size_t PREFIX_LENGTH = 7;

    void set_edit_costs(const EditCosts& costs) { costs_ = costs; }
    const EditCosts& edit_costs() const { return costs_; }

    // Build the symmetric delete index from an already-loaded Vocab
    void build_index(const Vocab& vocab) {
        vocab_ = &vocab;
        deletes_.clear();
        deletes_.reserve(vocab.size() * 6);

        for (uint32_t id = 1; id < vocab.size(); ++id) {
            const std::string& word = vocab.get_word(id);
            if (word.empty()) continue;

            std::string prefix =
                (word.size() > PREFIX_LENGTH) ? word.substr(0, PREFIX_LENGTH) : word;

            deletes_[prefix].push_back(id);

            std::unordered_set<std::string> del_set;
            generate_deletes(prefix, 0, del_set);
            for (const std::string& d : del_set) {
                deletes_[d].push_back(id);
            }
        }

        std::cout << "[SymSpell] Indexed " << (vocab.size() - 1) << " words into "
                  << deletes_.size() << " delete keys\n";
    }

    // Find all spelling candidates within max_edit_distance for a lowercase input word
    std::vector<Candidate> lookup(const std::string& input,
                                  int max_edit_distance = MAX_EDIT_DISTANCE) const {
        std::vector<Candidate> results;
        if (!vocab_ || input.empty()) return results;

        std::string query_prefix =
            (input.size() > PREFIX_LENGTH) ? input.substr(0, PREFIX_LENGTH) : input;

        std::unordered_set<uint32_t> seen_ids;
        std::unordered_set<std::string> query_keys;
        query_keys.insert(query_prefix);
        generate_deletes(query_prefix, 0, query_keys);

        for (const std::string& key : query_keys) {
            auto it = deletes_.find(key);
            if (it == deletes_.end()) continue;

            for (uint32_t id : it->second) {
                if (!seen_ids.insert(id).second) continue;

                const std::string& candidate_word = vocab_->get_word(id);
                int len_diff = std::abs(static_cast<int>(input.size()) -
                                        static_cast<int>(candidate_word.size()));
                if (len_diff > max_edit_distance) continue;

                int dist = damerau_levenshtein(input, candidate_word);
                if (dist <= max_edit_distance) {
                    results.push_back(Candidate{
                        .word_id = id,
                        .edit_distance = dist,
                        .qwerty_cost = qwerty_damerau_cost(input, candidate_word, costs_),
                        .frequency = vocab_->get_freq(id)
                    });
                }
            }
        }

        std::sort(results.begin(), results.end(),
                  [](const Candidate& a, const Candidate& b) {
                      if (a.edit_distance != b.edit_distance)
                          return a.edit_distance < b.edit_distance;
                      if (std::abs(a.qwerty_cost - b.qwerty_cost) > 1e-6)
                          return a.qwerty_cost < b.qwerty_cost;
                      return a.frequency > b.frequency;
                  });

        return results;
    }

    // Weighted Damerau-Levenshtein using QWERTY proximity and tunable costs
    static double qwerty_damerau_cost(const std::string& a,
                                      const std::string& b,
                                      const EditCosts& costs = EditCosts{}) {
        const size_t n = a.size();
        const size_t m = b.size();
        std::vector<std::vector<double>> dp(n + 1, std::vector<double>(m + 1, 0.0));

        for (size_t i = 1; i <= n; ++i) {
            double c = (a[i - 1] == '\'') ? costs.apostrophe_cost : costs.ins_del_cost;
            dp[i][0] = dp[i - 1][0] + c;
        }
        for (size_t j = 1; j <= m; ++j) {
            double c = (b[j - 1] == '\'') ? costs.apostrophe_cost : costs.ins_del_cost;
            dp[0][j] = dp[0][j - 1] + c;
        }

        for (size_t i = 1; i <= n; ++i) {
            for (size_t j = 1; j <= m; ++j) {
                double del_c = (a[i - 1] == '\'') ? costs.apostrophe_cost : costs.ins_del_cost;
                double ins_c = (b[j - 1] == '\'') ? costs.apostrophe_cost : costs.ins_del_cost;
                double sc = sub_cost(a[i - 1], b[j - 1], costs);

                dp[i][j] = std::min({
                    dp[i - 1][j] + del_c,
                    dp[i][j - 1] + ins_c,
                    dp[i - 1][j - 1] + sc
                });

                if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) {
                    dp[i][j] = std::min(dp[i][j], dp[i - 2][j - 2] + costs.transposition_cost);
                }
            }
        }
        return dp[n][m];
    }

private:
    const Vocab* vocab_ = nullptr;
    EditCosts costs_{};
    std::unordered_map<std::string, std::vector<uint32_t>> deletes_;

    void generate_deletes(const std::string& word, int depth,
                          std::unordered_set<std::string>& out) const {
        if (depth >= MAX_EDIT_DISTANCE || word.size() <= 1) return;

        for (size_t i = 0; i < word.size(); ++i) {
            std::string deleted = word;
            deleted.erase(i, 1);
            if (out.insert(deleted).second) {
                generate_deletes(deleted, depth + 1, out);
            }
        }
    }

    static int damerau_levenshtein(const std::string& a, const std::string& b) {
        const size_t n = a.size();
        const size_t m = b.size();
        std::vector<std::vector<int>> dp(n + 1, std::vector<int>(m + 1, 0));

        for (size_t i = 0; i <= n; ++i) dp[i][0] = static_cast<int>(i);
        for (size_t j = 0; j <= m; ++j) dp[0][j] = static_cast<int>(j);

        for (size_t i = 1; i <= n; ++i) {
            for (size_t j = 1; j <= m; ++j) {
                int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
                dp[i][j] = std::min({
                    dp[i - 1][j] + 1,
                    dp[i][j - 1] + 1,
                    dp[i - 1][j - 1] + cost
                });

                if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) {
                    dp[i][j] = std::min(dp[i][j], dp[i - 2][j - 2] + 1);
                }
            }
        }
        return dp[n][m];
    }

    static bool get_key_pos(char c, double& row, double& col) {
        if (c < 'a' || c > 'z') return false;
        static constexpr std::array<const char*, 3> rows = {
            "qwertyuiop", "asdfghjkl", "zxcvbnm"
        };
        static constexpr std::array<double, 3> row_offset = {0.0, 0.25, 0.75};

        for (size_t r = 0; r < rows.size(); ++r) {
            const char* p = rows[r];
            for (size_t col_idx = 0; p[col_idx] != '\0'; ++col_idx) {
                if (p[col_idx] == c) {
                    row = static_cast<double>(r);
                    col = static_cast<double>(col_idx) + row_offset[r];
                    return true;
                }
            }
        }
        return false;
    }

    static double sub_cost(char a, char b, const EditCosts& costs) {
        if (a == b) return 0.0;
        double r1 = 0, c1 = 0, r2 = 0, c2 = 0;
        if (!get_key_pos(a, r1, c1) || !get_key_pos(b, r2, c2)) {
            return 1.0;
        }
        double dist = std::hypot(r1 - r2, c1 - c2);
        return std::min(1.0, costs.sub_base + costs.sub_slope * dist);
    }
};
