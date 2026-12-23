// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The document: the root of the tree, its names (an atom table of its own), its URL, and the hooks through which the
// page hears of every change (style and layout go stale, scripts and pictures load, wrappers move).
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "base/url.hpp"
#include "dom/node.hpp"
#include "net/referrer.hpp"

namespace webkit {

/// What the page does when the tree changes. All calls come after the change.
class DocumentClient
{
public:
    virtual ~DocumentClient() = default;
    virtual void nodeInserted(Node& node) = 0;
    /// `Document::removedPrevious` and `removedNext` are the siblings that the node had.
    virtual void nodeRemoved(Node& node, Node& oldParent) = 0;
    virtual void attributeChanged(Element& element, Atom name, const std::string* oldValue) = 0;
    virtual void characterDataChanged(CharacterData& node, const std::string& oldValue) = 0;
    virtual void stateChanged(Element& element) = 0;
    /// A state of the pointer or the focus changed (:hover, :active, :focus, ...): no box changes but through the
    /// styles. `read`: a selector read that state of the element; else no style changes. `readInHas`: the argument of
    /// a :has() read it; else only the element, its siblings and the elements below them can change.
    virtual void pointerStateChanged(Element& element, bool read, bool readInHas)
    {
        (void)readInHas;
        if (read)
            stateChanged(element);
    }
    /// The adopted style sheets of `scope` (the document or a shadow root) changed; the document: one of them changed.
    virtual void styleSheetsChanged(Node& scope) { (void)scope; }
};

enum class ReadyState : std::uint8_t
{
    Loading,
    Interactive,
    Complete,
};

class Document final : public Node
{
public:
    Document();
    ~Document() override;

    AtomTable& atoms() noexcept { return atoms_; }

    Url url;
    std::string contentType = "text/html";
    std::string characterSet = "UTF-8";
    std::string referrer;  ///< the Referer that the request for the document had
    ReferrerPolicy referrerPolicy = ReferrerPolicy::Default;  ///< of the Referrer-Policy header, then of <meta name="referrer">
    /// Content-Security-Policy of the page: a style attribute does not apply; a <base> must pass this check.
    bool styleAttributesBlocked = false;
    std::function<bool(const Url&)> baseUrlAllowed;
    std::string lastModified;
    ReadyState readyState = ReadyState::Loading;
    bool quirksMode = false;
    DocumentClient* client = nullptr;
    AdoptedSheets adoptedSheets;  ///< they come after the sheets of the document's elements
    EventTarget* window = nullptr;  ///< the next stop of events after the document
    void* page = nullptr;           ///< the page that shows the document, if any

    /// Counts every change of the tree, attributes and text: caches of the bindings compare it.
    std::uint64_t version = 0;

    Element* documentElement() const noexcept;
    Element* head() const noexcept;
    Element* body() const noexcept;
    std::string title() const;
    void setTitle(std::string_view title);
    Element* getElementById(std::string_view id) const;
    /// The base URL: the first <base href>, else the document's URL.
    Url baseUrl() const;
    Url completeUrl(std::string_view relative) const;

    Element* createElement(std::string_view name);
    Element* createElementNS(Namespace ns, std::string_view name);

    // Called by the tree.
    void nodeInserted(Node& node);
    void nodeRemoved(Node& node, Node& oldParent);
    Node* removedPrevious = nullptr;  ///< (during nodeRemoved only)
    Node* removedNext = nullptr;
    void attributeChanged(Element& element, Atom name, const std::string* oldValue);
    void characterDataChanged(CharacterData& node, const std::string& oldValue);
    void stateChanged(Element& element);
    void pointerStateChanged(Element& element, bool read, bool readInHas);

    void guardRef() noexcept { ++guards_; }
    void guardDeref();

protected:
    Node* cloneSelf(Document& into) const override;

private:
    friend class Node;
    void lastRefGone();

    AtomTable atoms_;
    std::uint32_t guards_ = 0;
    bool tornDown_ = false;
};

/// While it lives, a style attribute applies also under a policy that refuses style attributes: the write comes from
/// script through the style object, which the policy allows.
struct StyleObjectWrite
{
    explicit StyleObjectWrite(Document& document) : document_(document), blocked_(document.styleAttributesBlocked)
    {
        document_.styleAttributesBlocked = false;
    }
    ~StyleObjectWrite() { document_.styleAttributesBlocked = blocked_; }
    StyleObjectWrite(const StyleObjectWrite&) = delete;
    StyleObjectWrite& operator=(const StyleObjectWrite&) = delete;

private:
    Document& document_;
    bool blocked_;
};

}  // namespace webkit
