// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "base/atom.hpp"

#include <cstring>

#include "base/string.hpp"

namespace webkit {

std::uint32_t hashString(std::string_view s) noexcept
{
    std::uint32_t h = 2166136261u;
    for (char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= 16777619u;
    }
    return h ? h : 1;
}

AtomTable::AtomTable(const AtomTable* parent)
    : parent_(parent), arena_(mem::Arena::Options{nullptr, 16 << 10, 1}), slots_(256, nullptr)
{
}

Atom AtomTable::findHere(std::string_view text, std::uint32_t hash) const
{
    const std::size_t mask = slots_.size() - 1;
    for (std::size_t i = hash & mask;; i = (i + 1) & mask) {
        const AtomData* d = slots_[i];
        if (!d)
            return Atom();
        if (d->hash == hash && d->length == text.size() && std::memcmp(d->chars, text.data(), text.size()) == 0)
            return Atom(d);
    }
}

Atom AtomTable::find(std::string_view text) const
{
    const std::uint32_t hash = hashString(text);
    for (const AtomTable* t = this; t; t = t->parent_)
        if (Atom a = t->findHere(text, hash))
            return a;
    return Atom();
}

void AtomTable::insert(const AtomData* d)
{
    if ((count_ + 1) * 2 > slots_.size()) {
        std::vector<const AtomData*> old(slots_.size() * 2, nullptr);
        old.swap(slots_);
        count_ = 0;
        for (const AtomData* e : old)
            if (e)
                insert(e);
    }
    const std::size_t mask = slots_.size() - 1;
    std::size_t i = d->hash & mask;
    while (slots_[i])
        i = (i + 1) & mask;
    slots_[i] = d;
    ++count_;
}

Atom AtomTable::intern(std::string_view text)
{
    const std::uint32_t hash = hashString(text);
    for (const AtomTable* t = this; t; t = t->parent_)
        if (Atom a = t->findHere(text, hash))
            return a;
    char* chars = static_cast<char*>(arena_.allocate(text.size() + 1, 1));
    if (!text.empty())
        std::memcpy(chars, text.data(), text.size());
    chars[text.size()] = 0;
    auto* d = arena_.create<AtomData>(AtomData{hash, std::uint32_t(text.size()), chars});
    insert(d);
    return Atom(d);
}

Atom AtomTable::internLower(std::string_view text)
{
    for (char c : text)
        if (c >= 'A' && c <= 'Z')
            return intern(asciiLower(text));
    return intern(text);
}

namespace names {
#define WEBKIT_DEFINE_NAME(id, text) Atom id;
WEBKIT_NAMES(WEBKIT_DEFINE_NAME)
#undef WEBKIT_DEFINE_NAME
}  // namespace names

AtomTable& staticAtoms()
{
    static AtomTable* table = [] {
        auto* t = new AtomTable();
#define WEBKIT_INTERN_NAME(id, text) names::id = t->intern(text);
        WEBKIT_NAMES(WEBKIT_INTERN_NAME)
#undef WEBKIT_INTERN_NAME
        return t;
    }();
    return *table;
}

}  // namespace webkit
