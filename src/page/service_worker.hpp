// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Service workers (WEBKIT_WITH_SERVICE_WORKERS): the registrations, and the workers that run for the pages of one tab.
// A worker is a script context of its own on the main thread, as a dedicated worker, but it lives longer than a page:
// it answers the requests of the pages that it controls, and also the request for the page itself. The registrations are
// in the data store (StorageBackend::Area::ServiceWorkers) with the text of their scripts: a worker starts without the
// network. A worker with nothing to do stops, and starts again with the next event.
//
// Each tab runs its own workers: `clients` has the pages of the tab only. Not here: push messages and background sync.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "base/url.hpp"
#include "dom/document.hpp"
#include "js/bindings.hpp"
#include "js/service_worker_views.hpp"
#include "net/loader.hpp"

namespace webkit {

class Page;
class ServiceWorkerHost;

/// One version of the script of a registration.
struct ServiceWorkerVersion
{
    std::uint64_t id = 0;
    std::string url;
    bool module = false;
    std::string source;
    std::map<std::string, std::string> imports;  ///< URL → text of importScripts and of the imports of modules
    std::vector<std::string> csp;                ///< the policy headers of the script
    std::string tlsVersion, tlsIssuer;           ///< of the connection that the script came from
    std::string state = "installing";            ///< as ServiceWorker.state
    bool skipWaiting = false;
    std::vector<std::function<void()>> whenActivated;
    std::unique_ptr<ServiceWorkerHost> host;  ///< while it runs
};

struct ServiceWorkerRegistration
{
    std::uint64_t id = 0;
    std::string key;  ///< of its storage: "site of the top page^origin"
    std::string scope;
    bool gone = false;  ///< unregistered: it goes with the pages that it controls
    bool updating = false;
    std::shared_ptr<ServiceWorkerVersion> installing, waiting, active;
};

class ServiceWorkers
{
public:
    explicit ServiceWorkers(Page& top);
    ~ServiceWorkers();

    using Registration = std::shared_ptr<ServiceWorkerRegistration>;
    using Version = std::shared_ptr<ServiceWorkerVersion>;
    /// Null: the worker does not answer, and the request goes to the network.
    using Answer = std::function<void(ResourceResponse*)>;
    /// `error`: "" or the name of the exception, a colon and its message.
    using Reply = std::function<void(const std::string& error, const ServiceWorkerView* view)>;

    /// A load of `page` starts. True: `answer` runs in a later task.
    bool intercept(Page& page, const std::shared_ptr<ResourceRequest>& request, Answer answer);
    /// The registration that controls a new document at `url`; null: none.
    Registration match(const std::string& key, const Url& url);
    std::vector<Registration> list(const std::string& key);
    static ServiceWorkerView viewOf(const ServiceWorkerRegistration& registration);

    void add(Page& page, Url script, const std::string& scope, bool module, Reply reply);
    void update(std::uint64_t registration, Reply reply);
    /// After a navigation into the scope: look for a new script.
    void softUpdate(const Registration& registration);
    bool remove(std::uint64_t registration);
    void post(std::uint64_t worker, std::shared_ptr<Message> message, const ServiceWorkerClient& from);

    // What a worker asks.
    void skipWaiting(ServiceWorkerHost& host);
    bool claim(ServiceWorkerHost& host);  ///< false: it is not the active worker
    std::vector<ServiceWorkerClient> clients(ServiceWorkerHost& host, bool uncontrolled);
    void postToClient(ServiceWorkerHost& host, const std::string& client, std::shared_ptr<Message> message);
    bool navigateClient(ServiceWorkerHost& host, const std::string& client, const Url& url);
    /// The answer of a fetch event. Null: none (the script did not call respondWith).
    void respond(std::uint64_t event, ResourceResponse* response);
    void piece(std::uint64_t event, std::string bytes, bool end, const std::string& error);
    bool takesPieces(std::uint64_t event) const;
#if WEBKIT_WITH_NOTIFICATIONS
    // The notifications of a registration (showNotification). `options`: JSON text of the script.
    struct Notice
    {
        std::uint64_t registration = 0;
        std::string title, options;
    };
    void showNotice(std::uint64_t registration, const std::string& body, const std::string& tag, Notice notice, std::function<void(bool ok)> shown);
    void closeNotice(std::uint64_t id);
    const std::map<std::uint64_t, Notice>& notices() const { return notices_; }
    /// clients.openWindow: only for a short time after a click on a notification.
    bool openWindow(const Url& url);
#endif
    /// The event is over, with what it had in waitUntil.
    void done(std::uint64_t event, bool ok);

    static std::string clientId(const Page& page);
    /// The key of the storage of a document at `url` in `page`.
    static std::string keyOf(const Page& page, const Url& url);
    Page& top() { return top_; }

private:
    friend class ServiceWorkerHost;
    struct Event
    {
        Version version;
        std::function<void(bool ok)> finished;
        std::shared_ptr<ResourceRequest> request;  ///< of a fetch event
        Answer answer;                             ///< until the script gave one
    };
    using Send = std::function<void(Bindings::Impl& d, std::uint64_t event)>;

    std::vector<Registration>& registrations(const std::string& key);
    void save(const ServiceWorkerRegistration& registration);
    void record(const std::string& key, const std::string& name, const std::string* text);
    Registration find(std::uint64_t id) const;
    Registration registrationOf(const Version& version) const;
    std::vector<Page*> pages(const std::string& key) const;
    bool controls(const Registration& registration) const;
    void tell(const Registration& registration, bool found = false);
    void controllerChanged(Page& page);

    void fetchScript(const std::string& key, const Url& url, const char* destination, std::function<void(ResourceResponse&&)> done);
    void install(const Registration& registration, const Version& version, Reply reply);
    void activate(const Registration& registration);
    void importsChanged(const Registration& registration, const Version& version, std::function<void(bool)> done);
    ServiceWorkerHost& start(const Registration& registration, const Version& version);
    void send(const Registration& registration, const Version& version, Send send, std::function<void(bool)> finished,
              std::shared_ptr<ResourceRequest> request = nullptr, Answer answer = nullptr);
    /// End the worker: its events fail.
    void stop(const Version& version);
    void stopWhenIdle(const Version& version);
    void later(std::function<void()> task);
    bool scriptsAllowed(const std::string& key) const;

#if WEBKIT_WITH_NOTIFICATIONS
    void noticeEvent(std::uint64_t id, const std::string& what);
    std::map<std::uint64_t, Notice> notices_;
    double noticeClick_ = -1e9;
#endif
    Page& top_;
    Loader loader_;  ///< for the scripts of the workers
    std::map<std::string, std::vector<Registration>> registrations_;  ///< by key, the last registration last
    std::map<std::uint64_t, Event> events_;
    std::vector<std::weak_ptr<ServiceWorkerVersion>> started_;    ///< they go before this
    std::vector<std::unique_ptr<ServiceWorkerHost>> stopped_;     ///< they go in a later task: their script can be on the stack
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

/// A worker that runs: the host of its script context.
class ServiceWorkerHost final : public ScriptHost
{
public:
    ServiceWorkerHost(ServiceWorkers& owner, const ServiceWorkers::Registration& registration, const ServiceWorkers::Version& version);
    ~ServiceWorkerHost() override;

    /// Run `ready` in a later task, after the script ran. False: it failed.
    void whenReady(std::function<void(bool ok)> ready);
    /// The text of a script of importScripts; throws nothing: an empty optional for a script that does not load.
    std::optional<std::string> importScript(Url url);
    Bindings::Impl& impl() { return bindings_->impl(); }
    bool ready() const { return ready_ && !failed_; }

    ServiceWorkers& owner;
    std::weak_ptr<ServiceWorkerRegistration> registration;
    std::weak_ptr<ServiceWorkerVersion> version;
    double lastEvent = 0;

    Document& document() override { return *doc_; }
    platform::Platform& platform() override;
    Loader& loader() override { return loader_; }
    CookieJar& cookies() override;
    std::string firstParty() override { return firstParty_; }
    bool strictFingerprintProtection() override;
    bool jitAllowed() override;
    bool webAssemblyAllowed() override;
    LayoutBox* updateLayout() override { return nullptr; }
    void updateStyle() override {}
    const css::MediaEnvironment& media() override;
    float viewportWidth() override { return 0; }
    float viewportHeight() override { return 0; }
    float scrollX() override { return 0; }
    float scrollY() override { return 0; }
    void scrollTo(float, float) override {}
    void elementScrolled(Element&) override {}
    void focusElement(Element*, bool) override {}
    Element* focusedElement() override { return nullptr; }
    void scheduleAnimationFrame() override {}
    void navigate(const Url&, bool) override {}
    void reload() override {}
    void historyGo(int) override {}
    int historyLength() override { return 0; }
    void historyPush(const Url&, const std::string&, bool) override {}
    std::string historyState() override { return std::string(); }
    std::vector<std::pair<std::string, std::string>>& storage(const std::string&, bool) override { return noStorage_; }
    std::vector<std::pair<std::string, std::string>>& databases(const std::string& origin) override;
    void storageChanged(const std::string& origin, bool databases, const std::string* name, const std::string* value) override;
    void consoleMessage(ConsoleLevel level, std::string_view text) override;
    std::string checkRequest(Url& url, const char* destination) override;
    bool runtimeCodeAllowed() override;
    void alert(const std::string&) override {}
    bool confirm(const std::string&) override { return false; }
    bool prompt(const std::string&, const std::string&, std::string&) override { return false; }
    void scriptMessage(const std::string&, const std::string&) override {}
    bool openWindow(const Url&, const std::string&) override { return false; }
    void closeWindow() override {}
    std::string userAgent() override;
    void titleChanged() override {}
    void submitForm(Element&, Element*) override {}
    bool isWorker() const override { return true; }
#if WEBKIT_WITH_NOTIFICATIONS
    std::shared_ptr<Notifications> notifications() override;
#endif
    void uncaughtError(const std::string&) override { failed_ = failed_ || !ready_; }
    std::vector<std::pair<std::string, std::string>>& caches(const std::string& origin) override;
    void cacheChanged(const std::string& origin, const std::string& name, const std::string* value) override;
    ServiceWorkers* serviceWorkers() override { return &owner; }
    ServiceWorkerHost* serviceWorker() override { return this; }

private:
    void run();
    void finishStart();

    Ref<Document> doc_{new Document()};
    Loader loader_;
    std::string firstParty_, key_;
    struct Policy;
    std::unique_ptr<Policy> policy_;
    std::unique_ptr<Bindings> bindings_;
    std::vector<std::function<void(bool)>> waiting_;
    bool ready_ = false, failed_ = false;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    std::vector<std::pair<std::string, std::string>> noStorage_;
};

}  // namespace webkit
