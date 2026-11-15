#include "gui/search/lyra_gui_ime.h"

#include <cstring>

namespace lyra::gui::ime {

void reset() {}
const char *preedit() { return ""; }
bool dictionary_available(Layout) { return false; }
size_t candidate_count(Layout) { return 0; }
const char *candidate(Layout, size_t) { return ""; }
bool select_candidate(Layout, size_t, char *, size_t) { return false; }
void process_kana_flick(Layout, const char *, char *, size_t) {}
void apply_kana_modifier(KanaModifier, char *, size_t) {}
void commit(Layout, char *, size_t) {}

void process_key(Layout, const char *key, char *text, size_t capacity)
{
    const size_t used = std::strlen(text);
    const size_t length = std::strlen(key);
    if (used < capacity && length < capacity - used)
        std::memcpy(text + used, key, length + 1);
}

bool backspace(Layout, char *text, size_t)
{
    size_t end = std::strlen(text);
    if (!end)
        return false;
    while (end && (static_cast<uint8_t>(text[--end]) & 0xc0) == 0x80) {}
    text[end] = '\0';
    return true;
}

void space(Layout layout, char *text, size_t capacity)
{
    process_key(layout, " ", text, capacity);
}

}  // namespace lyra::gui::ime
