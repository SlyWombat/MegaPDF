// What a font's name says about its weight (#878). No PDFium, so the tests can call it directly.
#ifndef MEGAPDF_FONT_NAMES_H_
#define MEGAPDF_FONT_NAMES_H_

#include <cstddef>
#include <cstring>
#include <string>

// Whether `name`, a /BaseFont as the document writes it, has Black or Heavy as a weight:
// "Arial-Black", "ArialBlack", "Frutiger-ExtraBlack". Some producers declare such a face as weight
// 400, so the number alone is not enough. "Blackadder" and "Heavyweight" are names, not weights: the
// word has to start after a break and end at one, and never opens the name.
inline bool NameHasHeavyWeightWord(const std::string& name) {
    auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    std::string face = name;
    if (face.size() > 7 && face[6] == '+') {   // a subset tag: six capitals and a plus
        bool tag = true;
        for (size_t i = 0; i < 6; i++) tag = tag && upper(face[i]);
        if (tag) face.erase(0, 7);
    }
    std::string folded;
    for (char c : face) folded += upper(c) ? static_cast<char>(c + 32) : c;
    for (const char* word : {"black", "heavy"}) {
        const size_t length = std::strlen(word);
        for (size_t at = folded.find(word, 1); at != std::string::npos; at = folded.find(word, at + 1)) {
            const char before = face[at - 1];
            const bool after_break = !upper(before) && !lower(before);
            const bool new_word = upper(face[at]) && lower(before);
            const bool after_degree = at >= 5 && (folded.compare(at - 5, 5, "extra") == 0 ||
                                                  folded.compare(at - 5, 5, "ultra") == 0);
            const bool ends = at + length >= face.size() || !lower(face[at + length]);
            if (ends && (after_break || new_word || after_degree)) return true;
        }
    }
    return false;
}

#endif  // MEGAPDF_FONT_NAMES_H_
