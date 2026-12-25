#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "symspell.hpp"
#include "user_profile.hpp"
#include "vocab.hpp"

struct ScoringParams {
    double typo_edit_penalty = 4.5;      // Non-word typos (proven best in --tune)
    double real_word_edit_penalty = 7.5; // Valid words: keeps [out] form -> form at trans=0.55
    double anagram_bonus = 1.0;          // Light boost for exact-letter-order typos
    double backoff_alpha = 0.4;
    uint64_t min_suggestion_freq = 200000ULL; // Skip obscure bottom-tier words when fixing unknown tokens
    double user_trigram_boost = 1.5;     // Personal trigram bonus per log(1 + count)
    double user_bigram_boost = 0.9;      // Personal bigram bonus per log(1 + count)
};

class ContextScorer {
public:
    explicit ContextScorer(const Vocab& vocab) : vocab_(vocab) {
        init_freq_overrides();
        init_contraction_map();
        init_default_ignore_list();
    }

    void set_scoring_params(const ScoringParams& params) { params_ = params; }
    const ScoringParams& scoring_params() const { return params_; }

    void set_user_profile(const UserProfile* profile) { profile_ = profile; }

    // Load space-separated "word1 word2 frequency" file
    bool load_bigrams(const std::string& filepath) {
        std::ifstream file(filepath);
        if (!file.is_open()) {
            std::cerr << "[ContextScorer] Failed to open: " << filepath << '\n';
            return false;
        }

        skip_utf8_bom(file);

        std::string w1, w2;
        uint64_t freq = 0;
        size_t loaded = 0;
        while (file >> w1 >> w2 >> freq) {
            uint32_t id1 = vocab_.get_id(w1);
            uint32_t id2 = vocab_.get_id(w2);
            if (id1 == 0 || id2 == 0) continue;

            uint64_t key = pack_bigram(id1, id2);
            bigrams_[key] = freq;
            prev_bigram_total_[id1] += freq;
            ++loaded;
        }

        std::cout << "[ContextScorer] Loaded " << loaded << " bigrams\n";
        return true;
    }

    // Load optional user whitelist/slang file (one word per line; '#' starts a comment)
    bool load_ignore_list(const std::string& filepath) {
        std::ifstream file(filepath);
        if (!file.is_open()) {
            return false; // Optional file; built-in slang defaults remain active
        }

        skip_utf8_bom(file);

        std::string line;
        size_t added = 0;
        while (std::getline(file, line)) {
            line = trim_copy(line);
            if (line.empty() || line[0] == '#') continue;

            size_t sep = line.find_first_of(" \t#");
            std::string word = (sep == std::string::npos) ? line : line.substr(0, sep);
            word = to_lower(word);
            if (!word.empty()) {
                ignored_.insert(word);
                ++added;
            }
        }

        std::cout << "[ContextScorer] Loaded " << added << " entries from " << filepath << '\n';
        return true;
    }

    bool is_ignored(const std::string& lower) const {
        return ignored_.find(lower) != ignored_.end();
    }

    uint64_t effective_freq(uint32_t id) const {
        auto it = freq_override_ids_.find(id);
        if (it != freq_override_ids_.end()) return it->second;
        return vocab_.get_freq(id);
    }

    uint64_t bigram_count(const std::string& prev1, const std::string& curr) const {
        uint32_t p1 = vocab_.get_id(to_lower(prev1));
        uint32_t c = vocab_.get_id(to_lower(curr));
        if (p1 == 0 || c == 0) return 0;
        auto it = bigrams_.find(pack_bigram(p1, c));
        return (it == bigrams_.end()) ? 0 : it->second;
    }

    std::string match_contraction(const std::string& lower) const {
        auto it = contraction_map_.find(lower);
        return (it == contraction_map_.end()) ? "" : it->second;
    }

    static bool is_same_letters(const std::string& a, const std::string& b) {
        if (a.size() != b.size() || a == b) return false;
        std::array<int, 256> counts{};
        for (unsigned char c : a) ++counts[c];
        for (unsigned char c : b) {
            if (--counts[c] < 0) return false;
        }
        return true;
    }

    // Reject tokens made entirely of one letter ("ee", "aaa", "www") or 3+ identical in a row
    static bool is_repeated_letter_word(const std::string& s) {
        if (s.size() < 2) return false;
        const int first = std::tolower(static_cast<unsigned char>(s[0]));
        int prev = first;
        bool all_same = true;
        int run = 1;

        for (size_t i = 1; i < s.size(); ++i) {
            const int cur = std::tolower(static_cast<unsigned char>(s[i]));
            if (cur != first) all_same = false;
            if (cur == prev) {
                if (++run >= 3) return true;
            } else {
                run = 1;
            }
            prev = cur;
        }
        return all_same;
    }

    double stupid_backoff_log_score(uint32_t prev1, uint32_t curr) const {
        if (prev1 != 0) {
            auto bi_it = bigrams_.find(pack_bigram(prev1, curr));
            auto tot_it = prev_bigram_total_.find(prev1);
            if (bi_it != bigrams_.end() && tot_it != prev_bigram_total_.end()) {
                uint64_t denom = std::max(tot_it->second, effective_freq(prev1));
                if (denom > 0) {
                    double p = static_cast<double>(bi_it->second) /
                               static_cast<double>(denom);
                    return std::log(p);
                }
            }
        }

        uint64_t unigram_freq = effective_freq(curr);
        uint64_t total = std::max<uint64_t>(1, vocab_.total_freq());
        double p = static_cast<double>(unigram_freq + 1) / static_cast<double>(total);
        return std::log(params_.backoff_alpha * p);
    }

    // Score and pick the best correction for `raw_word` given previous words
    std::string choose_best(const std::string& raw_word,
                            const std::string& prev1,
                            const std::string& prev2,
                            const SymSpell& spell) const {
        if (raw_word.empty()) return raw_word;

        std::string lower = to_lower(raw_word);

        // 1. User whitelist & built-in slang (overrides contractions and fuzzy lookup)
        if (is_ignored(lower)) {
            return raw_word;
        }

        // 1b. If the user has already learned this word via Undo / repeated use, leave it alone
        if (profile_ && profile_->get_unigram_count(lower) >= 2) {
            return raw_word;
        }

        // 2. O(1) fix for unambiguous apostrophe-less contractions
        std::string contraction = match_contraction(lower);
        if (!contraction.empty()) {
            if (profile_ && profile_->is_suppressed(lower, contraction)) {
                return raw_word;
            }
            return match_case(raw_word, contraction);
        }

        // 3. Never fuzzy-correct 1- or 2-letter tokens (keeps ok, ur, rn, fr, yo safe)
        if (lower.size() <= 2) {
            return raw_word;
        }

        // 3b. Leave repeated/stretched inputs untouched (eeee, aaaa, noooo, heyyy, bruhhh)
        if (is_repeated_letter_word(lower)) {
            return raw_word;
        }

        // 4. Protect short valid dictionary words (e.g. all, the, for, out, are)
        uint32_t self_id = vocab_.get_id(lower);
        bool is_real_word = (self_id != 0 && effective_freq(self_id) > 0);
        if (is_real_word && lower.size() <= 3) {
            return raw_word;
        }

        // 5. Scale edit distance by word length (len 3 -> dist 1, len >= 4 -> dist 2)
        const int max_dist = (lower.size() == 3) ? 1 : SymSpell::MAX_EDIT_DISTANCE;
        std::vector<Candidate> cands = spell.lookup(lower, max_dist);
        if (cands.empty()) return raw_word;

        if (is_real_word) {
            bool has_self = false;
            for (const auto& c : cands) {
                if (c.word_id == self_id) {
                    has_self = true;
                    break;
                }
            }
            if (!has_self) {
                cands.push_back(Candidate{self_id, 0, 0.0, effective_freq(self_id)});
            }
        }

        uint32_t p1 = prev1.empty() ? 0 : vocab_.get_id(to_lower(prev1));
        const std::string p1_lower = to_lower(prev1);
        const std::string p2_lower = to_lower(prev2);

        const double edit_penalty = is_real_word
                                        ? params_.real_word_edit_penalty
                                        : params_.typo_edit_penalty;

        double best_score = -1e18;
        uint32_t best_id = 0;

        for (const auto& c : cands) {
            if (c.word_id == 0) continue;
            const std::string& cand_word = vocab_.get_word(c.word_id);
            const uint64_t cand_freq = effective_freq(c.word_id);
            if (cand_word.empty() || cand_freq == 0) continue;

            // Skip any correction the user previously undid with Backspace
            if (profile_ && c.word_id != self_id &&
                profile_->is_suppressed(lower, cand_word)) {
                continue;
            }

            // Never rewrite a word into repeated-letter junk ("eee", "aaa", "www", "xxx")
            if (c.word_id != self_id && is_repeated_letter_word(cand_word)) {
                continue;
            }

            // Avoid turning unknown slang/names into obscure low-frequency dictionary entries
            if (!is_real_word && c.word_id != self_id &&
                cand_freq < params_.min_suggestion_freq) {
                continue;
            }

            const bool is_anagram = (!is_real_word && is_same_letters(lower, cand_word));

            // On short unknown words (len 4-5), don't rewrite 40-50% of the word
            // unless all the exact same letters are there
            if (!is_real_word && c.word_id != self_id && lower.size() <= 5 &&
                c.edit_distance >= 2 && !is_anagram) {
                continue;
            }

            double lm_score = stupid_backoff_log_score(p1, c.word_id);
            double score = lm_score - (edit_penalty * c.qwerty_cost);

            if (is_anagram && params_.anagram_bonus > 0.0) {
                score += params_.anagram_bonus;
            }

            // Personal trigram & bigram boosts from user_profile.bin
            if (profile_) {
                if (!p2_lower.empty() && !p1_lower.empty()) {
                    uint32_t tri = profile_->get_trigram_count(p2_lower, p1_lower, cand_word);
                    if (tri > 0) {
                        score += params_.user_trigram_boost * std::log1p(static_cast<double>(tri));
                    }
                }
                if (p1 != 0) {
                    uint32_t bi = profile_->get_bigram_count(pack_bigram(p1, c.word_id));
                    if (bi > 0) {
                        score += params_.user_bigram_boost * std::log1p(static_cast<double>(bi));
                    }
                }
            }

            if (score > best_score) {
                best_score = score;
                best_id = c.word_id;
            }
        }

        if (best_id == 0) return raw_word;
        const std::string& chosen = vocab_.get_word(best_id);
        if (chosen.empty()) return raw_word;
        return match_case(raw_word, chosen);
    }

    static uint64_t pack_bigram(uint32_t id1, uint32_t id2) {
        return (static_cast<uint64_t>(id1) << 32) | static_cast<uint64_t>(id2);
    }

    static std::string to_lower(const std::string& s) {
        std::string out = s;
        for (char& ch : out) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return out;
    }

    static std::string match_case(const std::string& original, const std::string& suggestion) {
        if (original.empty() || suggestion.empty()) return original;

        bool all_upper = true;
        bool has_alpha = false;
        for (char ch : original) {
            unsigned char uc = static_cast<unsigned char>(ch);
            if (std::isalpha(uc)) {
                has_alpha = true;
                if (!std::isupper(uc)) {
                    all_upper = false;
                    break;
                }
            }
        }

        std::string out = suggestion;
        if (has_alpha && all_upper && original.size() > 1) {
            for (char& ch : out) {
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            }
        } else if (std::isupper(static_cast<unsigned char>(original[0]))) {
            out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
        }
        return out;
    }

private:
    const Vocab& vocab_;
    const UserProfile* profile_ = nullptr;
    ScoringParams params_{};
    std::unordered_map<uint64_t, uint64_t> bigrams_;
    std::unordered_map<uint32_t, uint64_t> prev_bigram_total_;
    std::unordered_map<uint32_t, uint64_t> freq_override_ids_;
    std::unordered_map<std::string, std::string> contraction_map_;
    std::unordered_set<std::string> ignored_;

    static void skip_utf8_bom(std::ifstream& file) {
        char bom[3] = {};
        if (file.read(bom, 3) &&
            !(static_cast<unsigned char>(bom[0]) == 0xEF &&
              static_cast<unsigned char>(bom[1]) == 0xBB &&
              static_cast<unsigned char>(bom[2]) == 0xBF)) {
            file.seekg(0);
        }
    }

    static std::string trim_copy(const std::string& s) {
        size_t start = 0;
        while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
        size_t end = s.size();
        while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
        return s.substr(start, end - start);
    }

    void init_freq_overrides() {
        const std::pair<const char*, uint64_t> overrides[] = {
            {"don't", 500000000ULL},      {"i'm", 500000000ULL},
            {"it's", 480000000ULL},       {"can't", 350000000ULL},
            {"that's", 320000000ULL},     {"didn't", 280000000ULL},
            {"won't", 220000000ULL},      {"i've", 200000000ULL},
            {"i'll", 200000000ULL},       {"you're", 200000000ULL},
            {"doesn't", 180000000ULL},    {"hi", 180000000ULL},
            {"there's", 150000000ULL},    {"he's", 150000000ULL},
            {"they're", 140000000ULL},    {"we're", 140000000ULL},
            {"isn't", 140000000ULL},      {"wasn't", 130000000ULL},
            {"what's", 130000000ULL},     {"she's", 120000000ULL},
            {"i'd", 120000000ULL},        {"you'll", 120000000ULL},
            {"let's", 120000000ULL},      {"couldn't", 110000000ULL},
            {"wouldn't", 110000000ULL},   {"haven't", 100000000ULL},
            {"aren't", 95000000ULL},      {"shouldn't", 90000000ULL},
            {"you'd", 90000000ULL},       {"we'll", 90000000ULL},
            {"we've", 85000000ULL},       {"they've", 85000000ULL},
            {"here's", 85000000ULL},      {"they'll", 80000000ULL},
            {"hasn't", 65000000ULL},      {"he'll", 60000000ULL},
            {"who's", 60000000ULL},       {"hadn't", 55000000ULL},
            {"weren't", 55000000ULL},     {"he'd", 50000000ULL},
            {"she'll", 45000000ULL},      {"they'd", 45000000ULL},
            {"we'd", 45000000ULL},        {"it'll", 45000000ULL},
            {"where's", 45000000ULL},     {"she'd", 40000000ULL},
            {"it'd", 30000000ULL},        {"could've", 30000000ULL},
            {"should've", 30000000ULL},   {"someone's", 30000000ULL},
            {"covid", 30000000ULL},       {"something's", 20000000ULL},
            {"o'clock", 20000000ULL},     {"might've", 15000000ULL},
            {"somebody's", 15000000ULL},  {"who'd", 12000000ULL},
            {"why's", 12000000ULL},       {"who'll", 10000000ULL},
            {"why'd", 10000000ULL},       {"how'd", 10000000ULL},
            {"how'll", 8000000ULL},       {"mustn't", 8000000ULL},
            {"how're", 6000000ULL},       {"needn't", 6000000ULL},
            {"who're", 5000000ULL},       {"why're", 5000000ULL},
            {"you'v", 0ULL}
        };

        for (const auto& [word, freq] : overrides) {
            uint32_t id = vocab_.get_id(word);
            if (id != 0) {
                freq_override_ids_[id] = freq;
            }
        }
    }

    void init_contraction_map() {
        contraction_map_ = {
            {"didnt", "didn't"},       {"doesnt", "doesn't"},
            {"dont", "don't"},         {"isnt", "isn't"},
            {"arent", "aren't"},       {"havent", "haven't"},
            {"hasnt", "hasn't"},       {"hadnt", "hadn't"},
            {"wasnt", "wasn't"},       {"werent", "weren't"},
            {"wouldnt", "wouldn't"},   {"couldnt", "couldn't"},
            {"shouldnt", "shouldn't"}, {"mustnt", "mustn't"},
            {"neednt", "needn't"},     {"youre", "you're"},
            {"theyre", "they're"},     {"theyve", "they've"},
            {"youve", "you've"},       {"you'v", "you've"},
            {"wouldve", "would've"},   {"couldve", "could've"},
            {"shouldve", "should've"}, {"mightve", "might've"},
            {"whats", "what's"},       {"thats", "that's"},
            {"theres", "there's"},     {"heres", "here's"},
            {"wheres", "where's"},     {"whos", "who's"},
            {"oclock", "o'clock"},     {"ive", "I've"},
            {"im", "I'm"}
        };
    }

    void init_default_ignore_list() {
        ignored_ = {
            "ok", "okay", "ur", "rn", "fr", "idk", "tbh", "btw", "ngl",
            "imo", "imho", "irl", "nvm", "smh", "wyd", "wbu", "hbu",
            "brb", "afk", "fyi", "thx", "ty", "pls", "plz", "tho",
            "thru", "cuz", "bc", "ye", "yea", "yep", "yup", "nah",
            "nope", "bro", "bruh", "lol", "lmao", "rofl", "omg", "wtf",
            "gonna", "wanna", "gotta", "kinda", "sorta", "yo", "gg",
            "dm", "vs", "etc", "aka", "msg", "pic", "vid", "app", "dev", "fav"
        };
    }
};

