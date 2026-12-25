#pragma once

#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

class Vocab {
public:
  Vocab() {
    // Reserve ID 0 as invalid / unknown word
    id_to_word_.push_back("");
    id_to_freq_.push_back(0);
  }

  // Load a space-separated "word frequency" file (e.g.,
  // frequency_dictionary_en_82_765.txt)
  bool load_unigrams(const std::string &filepath) {
    std::ifstream file(filepath);
    if (!file.is_open()) {
      std::cerr << "[Vocab] Failed to open: " << filepath << '\n';
      return false;
    }

    // Skip optional UTF-8 BOM (EF BB BF) at the start of the file
    char bom[3] = {};
    if (file.read(bom, 3) && !(static_cast<unsigned char>(bom[0]) == 0xEF &&
                               static_cast<unsigned char>(bom[1]) == 0xBB &&
                               static_cast<unsigned char>(bom[2]) == 0xBF)) {
      file.seekg(0); // Not a BOM, rewind to the very beginning
    }

    std::string word;
    uint64_t freq = 0;
    while (file >> word >> freq) {
      uint32_t id = get_or_add(word, freq);
      total_freq_ += freq;
      (void)id; // silence unused warning
    }

    std::cout << "[Vocab] Loaded " << (id_to_word_.size() - 1)
              << " words (total count: " << total_freq_ << ")\n";
    return true;
  }

  // Add a word if missing, or update its base frequency
  uint32_t get_or_add(const std::string &word, uint64_t freq = 0) {
    auto it = word_to_id_.find(word);
    if (it != word_to_id_.end()) {
      id_to_freq_[it->second] = freq;
      return it->second;
    }

    uint32_t new_id = static_cast<uint32_t>(id_to_word_.size());
    id_to_word_.push_back(word);
    id_to_freq_.push_back(freq);
    word_to_id_.emplace(word, new_id);
    return new_id;
  }

  // Fast lookup: returns 0 if word is not in the vocabulary
  uint32_t get_id(const std::string &word) const {
    auto it = word_to_id_.find(word);
    return (it != word_to_id_.end()) ? it->second : 0;
  }

  const std::string &get_word(uint32_t id) const {
    if (id >= id_to_word_.size())
      return id_to_word_[0];
    return id_to_word_[id];
  }

  uint64_t get_freq(uint32_t id) const {
    if (id >= id_to_freq_.size())
      return 0;
    return id_to_freq_[id];
  }

  uint64_t total_freq() const { return total_freq_; }
  size_t size() const { return id_to_word_.size(); }

private:
  std::vector<std::string> id_to_word_;
  std::vector<uint64_t> id_to_freq_;
  std::unordered_map<std::string, uint32_t> word_to_id_;
  uint64_t total_freq_ = 0;
};
