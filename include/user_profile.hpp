#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

class UserProfile {
public:
    static constexpr char MAGIC[4] = {'A', 'C', 'U', 'P'};
    static constexpr uint32_t FORMAT_VERSION = 1;

    static std::string to_lower(const std::string& s) {
        std::string out = s;
        for (char& ch : out) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return out;
    }

    static std::string pack_suppression_key(const std::string& raw,
                                            const std::string& fixed) {
        return to_lower(raw) + "->" + to_lower(fixed);
    }

    static std::string pack_trigram_key(const std::string& p2,
                                        const std::string& p1,
                                        const std::string& curr) {
        return to_lower(p2) + "|" + to_lower(p1) + "|" + to_lower(curr);
    }

    void clear() {
        unigrams_.clear();
        bigrams_.clear();
        trigrams_.clear();
        suppressions_.clear();
        dirty_ = false;
    }

    bool is_dirty() const { return dirty_; }
    void mark_clean() { dirty_ = false; }

    size_t unigram_count() const { return unigrams_.size(); }
    size_t bigram_count() const { return bigrams_.size(); }
    size_t trigram_count() const { return trigrams_.size(); }
    size_t suppression_count() const { return suppressions_.size(); }

    void learn_unigram(const std::string& word, uint32_t delta = 1) {
        std::string key = to_lower(word);
        if (key.empty()) return;
        unigrams_[key] += delta;
        dirty_ = true;
    }

    void learn_bigram(uint64_t packed_key, uint32_t delta = 1) {
        if (packed_key == 0) return;
        bigrams_[packed_key] += delta;
        dirty_ = true;
    }

    void learn_trigram(const std::string& p2,
                       const std::string& p1,
                       const std::string& curr,
                       uint32_t delta = 1) {
        if (p2.empty() || p1.empty() || curr.empty()) return;
        trigrams_[pack_trigram_key(p2, p1, curr)] += delta;
        dirty_ = true;
    }

    void add_suppression(const std::string& raw, const std::string& fixed) {
        if (raw.empty() || fixed.empty()) return;
        suppressions_[pack_suppression_key(raw, fixed)] += 1;
        dirty_ = true;
    }

    bool is_suppressed(const std::string& raw, const std::string& fixed) const {
        return suppressions_.find(pack_suppression_key(raw, fixed)) != suppressions_.end();
    }

    uint32_t get_unigram_count(const std::string& word) const {
        auto it = unigrams_.find(to_lower(word));
        return (it == unigrams_.end()) ? 0 : it->second;
    }

    uint32_t get_bigram_count(uint64_t packed_key) const {
        auto it = bigrams_.find(packed_key);
        return (it == bigrams_.end()) ? 0 : it->second;
    }

    uint32_t get_trigram_count(const std::string& p2,
                               const std::string& p1,
                               const std::string& curr) const {
        if (p2.empty() || p1.empty() || curr.empty()) return 0;
        auto it = trigrams_.find(pack_trigram_key(p2, p1, curr));
        return (it == trigrams_.end()) ? 0 : it->second;
    }

    // Load compact binary profile from disk (returns false if absent or invalid)
    bool load(const std::string& filepath) {
        std::ifstream file(filepath, std::ios::binary);
        if (!file.is_open()) {
            return false;
        }

        char magic[4]{};
        uint32_t version = 0;
        uint32_t n_uni = 0, n_bi = 0, n_tri = 0, n_sup = 0;

        if (!file.read(magic, 4) ||
            magic[0] != MAGIC[0] || magic[1] != MAGIC[1] ||
            magic[2] != MAGIC[2] || magic[3] != MAGIC[3]) {
            return false;
        }
        if (!read_u32(file, version) || version != FORMAT_VERSION) return false;
        if (!read_u32(file, n_uni) || !read_u32(file, n_bi) ||
            !read_u32(file, n_tri) || !read_u32(file, n_sup)) {
            return false;
        }

        std::unordered_map<std::string, uint32_t> tmp_uni;
        std::unordered_map<uint64_t, uint32_t> tmp_bi;
        std::unordered_map<std::string, uint32_t> tmp_tri;
        std::unordered_map<std::string, uint32_t> tmp_sup;

        for (uint32_t i = 0; i < n_uni; ++i) {
            std::string k;
            uint32_t v = 0;
            if (!read_string(file, k) || !read_u32(file, v)) return false;
            tmp_uni[std::move(k)] = v;
        }
        for (uint32_t i = 0; i < n_bi; ++i) {
            uint64_t k = 0;
            uint32_t v = 0;
            if (!read_u64(file, k) || !read_u32(file, v)) return false;
            tmp_bi[k] = v;
        }
        for (uint32_t i = 0; i < n_tri; ++i) {
            std::string k;
            uint32_t v = 0;
            if (!read_string(file, k) || !read_u32(file, v)) return false;
            tmp_tri[std::move(k)] = v;
        }
        for (uint32_t i = 0; i < n_sup; ++i) {
            std::string k;
            uint32_t v = 0;
            if (!read_string(file, k) || !read_u32(file, v)) return false;
            tmp_sup[std::move(k)] = v;
        }

        unigrams_ = std::move(tmp_uni);
        bigrams_ = std::move(tmp_bi);
        trigrams_ = std::move(tmp_tri);
        suppressions_ = std::move(tmp_sup);
        dirty_ = false;
        return true;
    }

    // Write compact binary profile to disk (call off the WH_KEYBOARD_LL hook thread)
    bool save(const std::string& filepath) const {
        std::ofstream file(filepath, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            return false;
        }

        file.write(MAGIC, 4);
        write_u32(file, FORMAT_VERSION);
        write_u32(file, static_cast<uint32_t>(unigrams_.size()));
        write_u32(file, static_cast<uint32_t>(bigrams_.size()));
        write_u32(file, static_cast<uint32_t>(trigrams_.size()));
        write_u32(file, static_cast<uint32_t>(suppressions_.size()));

        for (const auto& [k, v] : unigrams_) {
            write_string(file, k);
            write_u32(file, v);
        }
        for (const auto& [k, v] : bigrams_) {
            write_u64(file, k);
            write_u32(file, v);
        }
        for (const auto& [k, v] : trigrams_) {
            write_string(file, k);
            write_u32(file, v);
        }
        for (const auto& [k, v] : suppressions_) {
            write_string(file, k);
            write_u32(file, v);
        }

        if (file.good()) {
            dirty_ = false;
            return true;
        }
        return false;
    }

private:
    std::unordered_map<std::string, uint32_t> unigrams_;
    std::unordered_map<uint64_t, uint32_t> bigrams_;
    std::unordered_map<std::string, uint32_t> trigrams_;
    std::unordered_map<std::string, uint32_t> suppressions_;
    mutable bool dirty_ = false;

    static void write_u16(std::ofstream& out, uint16_t v) {
        out.write(reinterpret_cast<const char*>(&v), sizeof(v));
    }
    static void write_u32(std::ofstream& out, uint32_t v) {
        out.write(reinterpret_cast<const char*>(&v), sizeof(v));
    }
    static void write_u64(std::ofstream& out, uint64_t v) {
        out.write(reinterpret_cast<const char*>(&v), sizeof(v));
    }
    static void write_string(std::ofstream& out, const std::string& s) {
        const uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
        write_u16(out, len);
        if (len > 0) out.write(s.data(), len);
    }

    static bool read_u16(std::ifstream& in, uint16_t& v) {
        return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(v)));
    }
    static bool read_u32(std::ifstream& in, uint32_t& v) {
        return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(v)));
    }
    static bool read_u64(std::ifstream& in, uint64_t& v) {
        return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(v)));
    }
    static bool read_string(std::ifstream& in, std::string& s) {
        uint16_t len = 0;
        if (!read_u16(in, len)) return false;
        s.resize(len);
        if (len > 0 && !in.read(s.data(), len)) return false;
        return true;
    }
};
