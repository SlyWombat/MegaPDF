// Letter tests that give the same answer on every machine (#756, #837). No PDFium, no locale:
// iswlower() depends on both, and the core's output may not.
#ifndef MEGAPDF_LETTERS_H_
#define MEGAPDF_LETTERS_H_

// A lower-case Latin letter up to U+017F: every letter of the languages the apps speak. Greek and
// Cyrillic are left out because they were not measured.
inline bool IsLowerLetter(unsigned int cp) {
    if (cp >= 'a' && cp <= 'z') return true;
    if (cp >= 0x00DF && cp <= 0x00FF) return cp != 0x00F7;   // the division sign
    // Latin Extended-A alternates capital and small, and changes step twice.
    if ((cp >= 0x0100 && cp <= 0x0137) || (cp >= 0x014A && cp <= 0x0177)) return (cp & 1) == 1;
    if ((cp >= 0x0139 && cp <= 0x0148) || (cp >= 0x0179 && cp <= 0x017E)) return (cp & 1) == 0;
    return cp == 0x0138 || cp == 0x0149 || cp == 0x017F;     // small letters with no capital beside them
}

#endif  // MEGAPDF_LETTERS_H_
