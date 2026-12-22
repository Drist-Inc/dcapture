#include "portal_dbus.hpp"

#ifndef DCAPTURE_HAVE_DBUS_HEADERS
#if __has_include(<dbus/dbus.h>)
#define DCAPTURE_HAVE_DBUS_HEADERS 1
#else
#define DCAPTURE_HAVE_DBUS_HEADERS 0
#endif
#endif

#if DCAPTURE_HAVE_DBUS_HEADERS

#include <dbus/dbus.h>
#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

namespace dcapture::linux_detail {
    namespace {

        constexpr const char* kPortalDest = "org.freedesktop.portal.Desktop";
        constexpr const char* kPortalPath = "/org/freedesktop/portal/desktop";
        constexpr const char* kScreenCastIface = "org.freedesktop.portal.ScreenCast";
        constexpr const char* kRequestIface = "org.freedesktop.portal.Request";
        constexpr const char* kSessionIface = "org.freedesktop.portal.Session";
        constexpr const char* kDbusDest = "org.freedesktop.DBus";
        constexpr const char* kDbusPath = "/org/freedesktop/DBus";
        constexpr const char* kDbusIface = "org.freedesktop.DBus";
        constexpr const char* kPropertiesIface = "org.freedesktop.DBus.Properties";
        constexpr std::string_view kRequestPathPrefix = "/org/freedesktop/portal/desktop/request/";

        constexpr uint32_t kPortalSourceMonitor = 1u;
        constexpr uint32_t kPortalSourceWindow = 2u;

        constexpr uint32_t kPortalCursorHidden = 1u;
        constexpr uint32_t kPortalCursorEmbedded = 2u;
        constexpr uint32_t kPortalCursorMetadata = 4u;

        constexpr uint32_t kPortalPersistRevoked = 2u;
        constexpr int kAvailabilityTimeoutMs = 1500;
        constexpr int kDispatchSliceMs = 50;
        constexpr size_t kMaxPendingResponses = 16;
        constexpr size_t kMaxClosedSessionPaths = 16;

        struct DbusLib {
            decltype(&::dbus_threads_init_default) threads_init_default = nullptr;
            decltype(&::dbus_error_init) error_init = nullptr;
            decltype(&::dbus_error_free) error_free = nullptr;
            decltype(&::dbus_error_is_set) error_is_set = nullptr;
            decltype(&::dbus_validate_path) validate_path = nullptr;
            decltype(&::dbus_bus_get_private) bus_get_private = nullptr;
            decltype(&::dbus_bus_get_unique_name) bus_get_unique_name = nullptr;
            decltype(&::dbus_bus_add_match) bus_add_match = nullptr;
            decltype(&::dbus_connection_set_exit_on_disconnect) connection_set_exit_on_disconnect = nullptr;
            decltype(&::dbus_connection_close) connection_close = nullptr;
            decltype(&::dbus_connection_unref) connection_unref = nullptr;
            decltype(&::dbus_connection_send) connection_send = nullptr;
            decltype(&::dbus_connection_send_with_reply) connection_send_with_reply = nullptr;
            decltype(&::dbus_connection_send_with_reply_and_block) connection_send_with_reply_and_block = nullptr;
            decltype(&::dbus_connection_read_write_dispatch) connection_read_write_dispatch = nullptr;
            decltype(&::dbus_connection_read_write) connection_read_write = nullptr;
            decltype(&::dbus_connection_dispatch) connection_dispatch = nullptr;
            decltype(&::dbus_connection_get_is_connected) connection_get_is_connected = nullptr;
            decltype(&::dbus_connection_add_filter) connection_add_filter = nullptr;
            decltype(&::dbus_connection_remove_filter) connection_remove_filter = nullptr;
            decltype(&::dbus_pending_call_get_completed) pending_call_get_completed = nullptr;
            decltype(&::dbus_pending_call_steal_reply) pending_call_steal_reply = nullptr;
            decltype(&::dbus_pending_call_cancel) pending_call_cancel = nullptr;
            decltype(&::dbus_pending_call_unref) pending_call_unref = nullptr;
            decltype(&::dbus_message_new_method_call) message_new_method_call = nullptr;
            decltype(&::dbus_message_ref) message_ref = nullptr;
            decltype(&::dbus_message_unref) message_unref = nullptr;
            decltype(&::dbus_message_get_type) message_get_type = nullptr;
            decltype(&::dbus_message_is_signal) message_is_signal = nullptr;
            decltype(&::dbus_message_get_path) message_get_path = nullptr;
            decltype(&::dbus_message_get_sender) message_get_sender = nullptr;
            decltype(&::dbus_message_get_error_name) message_get_error_name = nullptr;
            decltype(&::dbus_message_iter_init) message_iter_init = nullptr;
            decltype(&::dbus_message_iter_init_append) message_iter_init_append = nullptr;
            decltype(&::dbus_message_iter_get_arg_type) message_iter_get_arg_type = nullptr;
            decltype(&::dbus_message_iter_next) message_iter_next = nullptr;
            decltype(&::dbus_message_iter_recurse) message_iter_recurse = nullptr;
            decltype(&::dbus_message_iter_get_basic) message_iter_get_basic = nullptr;
            decltype(&::dbus_message_iter_append_basic) message_iter_append_basic = nullptr;
            decltype(&::dbus_message_iter_open_container) message_iter_open_container = nullptr;
            decltype(&::dbus_message_iter_close_container) message_iter_close_container = nullptr;
            decltype(&::dbus_message_iter_abandon_container) message_iter_abandon_container = nullptr;
        };

        std::optional<DbusLib> load_dbus_lib() noexcept {
            void* handle = ::dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_LOCAL);
            if (!handle)
                return std::nullopt;

            const auto load = [&]<class T>(T& fn, const char* symbol) noexcept {
                fn = reinterpret_cast<T>(::dlsym(handle, symbol));
                return fn != nullptr;
            };

            DbusLib lib{};
            const bool ok =
                load(lib.threads_init_default, "dbus_threads_init_default") &&
                load(lib.error_init, "dbus_error_init") && load(lib.error_free, "dbus_error_free") &&
                load(lib.error_is_set, "dbus_error_is_set") && load(lib.bus_get_private, "dbus_bus_get_private") &&
                load(lib.bus_get_unique_name, "dbus_bus_get_unique_name") &&
                load(lib.bus_add_match, "dbus_bus_add_match") &&
                load(lib.connection_set_exit_on_disconnect, "dbus_connection_set_exit_on_disconnect") &&
                load(lib.connection_close, "dbus_connection_close") &&
                load(lib.connection_unref, "dbus_connection_unref") &&
                load(lib.connection_send, "dbus_connection_send") &&
                load(lib.connection_send_with_reply, "dbus_connection_send_with_reply") &&
                load(lib.connection_send_with_reply_and_block, "dbus_connection_send_with_reply_and_block") &&
                load(lib.connection_read_write_dispatch, "dbus_connection_read_write_dispatch") &&
                load(lib.connection_read_write, "dbus_connection_read_write") &&
                load(lib.connection_dispatch, "dbus_connection_dispatch") &&
                load(lib.connection_get_is_connected, "dbus_connection_get_is_connected") &&
                load(lib.connection_add_filter, "dbus_connection_add_filter") &&
                load(lib.connection_remove_filter, "dbus_connection_remove_filter") &&
                load(lib.pending_call_get_completed, "dbus_pending_call_get_completed") &&
                load(lib.pending_call_steal_reply, "dbus_pending_call_steal_reply") &&
                load(lib.pending_call_cancel, "dbus_pending_call_cancel") &&
                load(lib.pending_call_unref, "dbus_pending_call_unref") &&
                load(lib.message_new_method_call, "dbus_message_new_method_call") &&
                load(lib.message_ref, "dbus_message_ref") && load(lib.message_unref, "dbus_message_unref") &&
                load(lib.message_get_type, "dbus_message_get_type") &&
                load(lib.message_is_signal, "dbus_message_is_signal") &&
                load(lib.message_get_path, "dbus_message_get_path") &&
                load(lib.message_get_sender, "dbus_message_get_sender") &&
                load(lib.message_get_error_name, "dbus_message_get_error_name") &&
                load(lib.message_iter_init, "dbus_message_iter_init") &&
                load(lib.message_iter_init_append, "dbus_message_iter_init_append") &&
                load(lib.message_iter_get_arg_type, "dbus_message_iter_get_arg_type") &&
                load(lib.message_iter_next, "dbus_message_iter_next") &&
                load(lib.message_iter_recurse, "dbus_message_iter_recurse") &&
                load(lib.message_iter_get_basic, "dbus_message_iter_get_basic") &&
                load(lib.message_iter_append_basic, "dbus_message_iter_append_basic") &&
                load(lib.message_iter_open_container, "dbus_message_iter_open_container") &&
                load(lib.message_iter_close_container, "dbus_message_iter_close_container") &&
                load(lib.message_iter_abandon_container, "dbus_message_iter_abandon_container");

            if (!ok) {
                ::dlclose(handle);
                return std::nullopt;
            }

            // Optional symbol (libdbus >= 1.6); we also have manual path validation fallback.
            (void) load(lib.validate_path, "dbus_validate_path");

            lib.threads_init_default();
            // Keep libdbus-1.so.3 loaded for process lifetime.
            return lib;
        }

        const DbusLib* dbus_lib() noexcept {
            static const std::optional<DbusLib> loaded = load_dbus_lib();
            return loaded.has_value() ? &(*loaded) : nullptr;
        }

        class DbusErrorGuard final {
        public:
            explicit DbusErrorGuard(const DbusLib& lib) noexcept
                : lib_(lib) {
                lib_.error_init(&error_);
            }

            ~DbusErrorGuard() noexcept { lib_.error_free(&error_); }

            DbusErrorGuard(const DbusErrorGuard&) = delete;
            DbusErrorGuard& operator=(const DbusErrorGuard&) = delete;

            DBusError* get() noexcept { return &error_; }
            [[nodiscard]] bool is_set() const noexcept { return lib_.error_is_set(&error_) != 0; }
            [[nodiscard]] std::string message() const {
                if (!is_set())
                    return {};
                if (error_.message && error_.message[0] != '\0')
                    return error_.message;
                if (error_.name && error_.name[0] != '\0')
                    return error_.name;
                return "D-Bus error";
            }

            void reset() noexcept {
                lib_.error_free(&error_);
                lib_.error_init(&error_);
            }

        private:
            const DbusLib& lib_;
            DBusError error_{};
        };

        class DbusMessagePtr final {
        public:
            DbusMessagePtr() noexcept = default;
            DbusMessagePtr(const DbusLib* lib, DBusMessage* msg) noexcept
                : lib_(lib)
                , msg_(msg) {}

            ~DbusMessagePtr() noexcept { reset(); }

            DbusMessagePtr(const DbusMessagePtr&) = delete;
            DbusMessagePtr& operator=(const DbusMessagePtr&) = delete;

            DbusMessagePtr(DbusMessagePtr&& other) noexcept
                : lib_(other.lib_)
                , msg_(std::exchange(other.msg_, nullptr)) {}

            DbusMessagePtr& operator=(DbusMessagePtr&& other) noexcept {
                if (this != &other) {
                    reset();
                    lib_ = other.lib_;
                    msg_ = std::exchange(other.msg_, nullptr);
                }
                return *this;
            }

            void reset(DBusMessage* next = nullptr) noexcept {
                if (msg_ && lib_)
                    lib_->message_unref(msg_);
                msg_ = next;
            }

            [[nodiscard]] DBusMessage* get() const noexcept { return msg_; }
            explicit operator bool() const noexcept { return msg_ != nullptr; }

        private:
            const DbusLib* lib_ = nullptr;
            DBusMessage* msg_ = nullptr;
        };

        class DbusPendingPtr final {
        public:
            DbusPendingPtr(const DbusLib& lib, DBusPendingCall* pending) noexcept
                : lib_(lib)
                , pending_(pending) {}

            ~DbusPendingPtr() noexcept {
                if (pending_) {
                    lib_.pending_call_cancel(pending_);
                    lib_.pending_call_unref(pending_);
                }
            }

            DbusPendingPtr(const DbusPendingPtr&) = delete;
            DbusPendingPtr& operator=(const DbusPendingPtr&) = delete;

            [[nodiscard]] DBusPendingCall* get() const noexcept { return pending_; }
            explicit operator bool() const noexcept { return pending_ != nullptr; }

        private:
            const DbusLib& lib_;
            DBusPendingCall* pending_ = nullptr;
        };

        class DbusPrivateConnection final {
        public:
            DbusPrivateConnection() noexcept = default;
            DbusPrivateConnection(const DbusLib* lib, DBusConnection* conn) noexcept
                : lib_(lib)
                , conn_(conn) {}

            ~DbusPrivateConnection() noexcept { reset(); }

            DbusPrivateConnection(const DbusPrivateConnection&) = delete;
            DbusPrivateConnection& operator=(const DbusPrivateConnection&) = delete;

            DbusPrivateConnection(DbusPrivateConnection&& other) noexcept
                : lib_(other.lib_)
                , conn_(std::exchange(other.conn_, nullptr)) {}

            DbusPrivateConnection& operator=(DbusPrivateConnection&& other) noexcept {
                if (this != &other) {
                    reset();
                    lib_ = other.lib_;
                    conn_ = std::exchange(other.conn_, nullptr);
                }
                return *this;
            }

            void reset() noexcept {
                if (conn_ && lib_) {
                    lib_->connection_close(conn_);
                    lib_->connection_unref(conn_);
                }
                conn_ = nullptr;
            }

            [[nodiscard]] DBusConnection* get() const noexcept { return conn_; }
            explicit operator bool() const noexcept { return conn_ != nullptr; }

        private:
            const DbusLib* lib_ = nullptr;
            DBusConnection* conn_ = nullptr;
        };

        // RAII guard for D-Bus append containers so failed writes always abandon opened containers.
        class ScopedDbusContainer final {
        public:
            ScopedDbusContainer(const DbusLib& lib, DBusMessageIter* parent) noexcept
                : lib_(lib)
                , parent_(parent) {}

            ~ScopedDbusContainer() noexcept { abandon(); }

            ScopedDbusContainer(const ScopedDbusContainer&) = delete;
            ScopedDbusContainer& operator=(const ScopedDbusContainer&) = delete;

            bool open(int type, const char* contained_signature) noexcept {
                if (opened_)
                    return false;
                opened_ = lib_.message_iter_open_container(parent_, type, contained_signature, &sub_) != 0;
                return opened_;
            }

            bool close() noexcept {
                if (!opened_)
                    return false;
                opened_ = false;
                return lib_.message_iter_close_container(parent_, &sub_) != 0;
            }

            void abandon() noexcept {
                if (opened_) {
                    opened_ = false;
                    lib_.message_iter_abandon_container(parent_, &sub_);
                }
            }

            DBusMessageIter* get() noexcept { return &sub_; }

        private:
            const DbusLib& lib_;
            DBusMessageIter* parent_ = nullptr;
            DBusMessageIter sub_{};
            bool opened_ = false;
        };

        std::string next_token(const char* prefix) {
            static std::atomic<uint64_t> counter{1};
            const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
            const auto pid = static_cast<uint64_t>(::getpid());
            return std::string(prefix) + "_" + std::to_string(pid) + "_" + std::to_string(seq);
        }

        std::string sanitize_sender(std::string_view sender) {
            if (!sender.empty() && sender.front() == ':')
                sender.remove_prefix(1);
            std::string out(sender);
            std::replace(out.begin(), out.end(), '.', '_');
            return out;
        }

        bool is_valid_object_path(const DbusLib* lib, const std::string& path) noexcept {
            if (path.empty() || path.front() != '/')
                return false;
            if (lib && lib->validate_path) {
                return lib->validate_path(path.c_str(), nullptr) != 0;
            }
            if (path.size() > 1 && path.back() == '/')
                return false;
            char prev = '\0';
            for (char ch : path) {
                if (ch == '/' && prev == '/')
                    return false;
                const bool ok = (ch == '/') || (ch == '_') || (ch >= '0' && ch <= '9') ||
                                (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
                if (!ok)
                    return false;
                prev = ch;
            }
            return true;
        }

        bool append_dict_string(const DbusLib& lib, DBusMessageIter* dict, const char* key, const char* value) noexcept {
            ScopedDbusContainer entry(lib, dict);
            if (!entry.open(DBUS_TYPE_DICT_ENTRY, nullptr))
                return false;
            if (!lib.message_iter_append_basic(entry.get(), DBUS_TYPE_STRING, &key))
                return false;
            ScopedDbusContainer variant(lib, entry.get());
            if (!variant.open(DBUS_TYPE_VARIANT, "s") ||
                !lib.message_iter_append_basic(variant.get(), DBUS_TYPE_STRING, &value) || !variant.close()) {
                return false;
            }
            return entry.close();
        }

        bool append_dict_uint32(const DbusLib& lib, DBusMessageIter* dict, const char* key, uint32_t value) noexcept {
            dbus_uint32_t val = value;
            ScopedDbusContainer entry(lib, dict);
            if (!entry.open(DBUS_TYPE_DICT_ENTRY, nullptr))
                return false;
            if (!lib.message_iter_append_basic(entry.get(), DBUS_TYPE_STRING, &key))
                return false;
            ScopedDbusContainer variant(lib, entry.get());
            if (!variant.open(DBUS_TYPE_VARIANT, "u") ||
                !lib.message_iter_append_basic(variant.get(), DBUS_TYPE_UINT32, &val) || !variant.close()) {
                return false;
            }
            return entry.close();
        }

        bool append_dict_bool(const DbusLib& lib, DBusMessageIter* dict, const char* key, bool value) noexcept {
            dbus_bool_t val = value ? 1 : 0;
            ScopedDbusContainer entry(lib, dict);
            if (!entry.open(DBUS_TYPE_DICT_ENTRY, nullptr))
                return false;
            if (!lib.message_iter_append_basic(entry.get(), DBUS_TYPE_STRING, &key))
                return false;
            ScopedDbusContainer variant(lib, entry.get());
            if (!variant.open(DBUS_TYPE_VARIANT, "b") ||
                !lib.message_iter_append_basic(variant.get(), DBUS_TYPE_BOOLEAN, &val) || !variant.close()) {
                return false;
            }
            return entry.close();
        }

        std::string message_error_text(const DbusLib& lib, DBusMessage* reply) {
            const char* name = lib.message_get_error_name(reply);
            std::string text = name ? name : "D-Bus method error";
            DBusMessageIter iter{};
            if (lib.message_iter_init(reply, &iter) && lib.message_iter_get_arg_type(&iter) == DBUS_TYPE_STRING) {
                const char* detail = nullptr;
                lib.message_iter_get_basic(&iter, &detail);
                if (detail && detail[0] != '\0') {
                    text += ": ";
                    text += detail;
                }
            }
            return text;
        }

        bool query_property_uint32(const DbusLib& lib,
                                   DBusConnection* conn,
                                   const char* iface,
                                   const char* prop,
                                   int timeout_ms,
                                   uint32_t& out) {
            DbusMessagePtr msg(&lib, lib.message_new_method_call(kPortalDest, kPortalPath, kPropertiesIface, "Get"));
            if (!msg)
                return false;
            DBusMessageIter iter{};
            lib.message_iter_init_append(msg.get(), &iter);
            if (!lib.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &iface) ||
                !lib.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &prop)) {
                return false;
            }
            DbusErrorGuard err(lib);
            DbusMessagePtr reply(&lib, lib.connection_send_with_reply_and_block(conn, msg.get(), timeout_ms, err.get()));
            if (!reply || err.is_set() || lib.message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_ERROR)
                return false;
            DBusMessageIter riter{};
            if (!lib.message_iter_init(reply.get(), &riter) ||
                lib.message_iter_get_arg_type(&riter) != DBUS_TYPE_VARIANT) {
                return false;
            }
            DBusMessageIter variant{};
            lib.message_iter_recurse(&riter, &variant);
            if (lib.message_iter_get_arg_type(&variant) != DBUS_TYPE_UINT32)
                return false;
            dbus_uint32_t val = 0;
            lib.message_iter_get_basic(&variant, &val);
            out = val;
            return true;
        }

        std::string query_portal_unique_owner(const DbusLib& lib, DBusConnection* conn, int timeout_ms) {
            DbusMessagePtr msg(&lib, lib.message_new_method_call(kDbusDest, kDbusPath, kDbusIface, "GetNameOwner"));
            if (!msg)
                return {};
            const char* name = kPortalDest;
            DBusMessageIter iter{};
            lib.message_iter_init_append(msg.get(), &iter);
            if (!lib.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &name))
                return {};
            DbusErrorGuard err(lib);
            DbusMessagePtr reply(&lib, lib.connection_send_with_reply_and_block(conn, msg.get(), timeout_ms, err.get()));
            if (!reply || err.is_set() || lib.message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_ERROR)
                return {};
            DBusMessageIter riter{};
            if (!lib.message_iter_init(reply.get(), &riter) ||
                lib.message_iter_get_arg_type(&riter) != DBUS_TYPE_STRING) {
                return {};
            }
            const char* owner = nullptr;
            lib.message_iter_get_basic(&riter, &owner);
            return owner ? std::string(owner) : std::string{};
        }

        uint32_t select_source_types(SourceKind kind) noexcept {
            switch (kind) {
                case SourceKind::Screen:
                    return kPortalSourceMonitor;
                case SourceKind::Window:
                    return kPortalSourceWindow;
                case SourceKind::Portal:
                    return kPortalSourceMonitor | kPortalSourceWindow;
            }
            return kPortalSourceMonitor | kPortalSourceWindow;
        }

        uint32_t select_cursor_mode(bool embed_cursor, uint32_t available_modes) noexcept {
            if (embed_cursor && (available_modes & kPortalCursorEmbedded) != 0)
                return kPortalCursorEmbedded;
            if ((available_modes & kPortalCursorMetadata) != 0)
                return kPortalCursorMetadata;
            if ((available_modes & kPortalCursorEmbedded) != 0)
                return kPortalCursorEmbedded;
            return kPortalCursorHidden;
        }

    } // namespace

    struct PortalScreenCastSession::Impl {
        const DbusLib* lib = nullptr;
        DbusPrivateConnection conn;
        bool filter_installed = false;
        std::string portal_unique_owner;
        std::string session_handle;
        std::string restore_token;
        std::atomic<bool> session_closed{false};
        std::map<std::string, DbusMessagePtr> responses;
        std::set<std::string> closed_session_paths;

        static DBusHandlerResult filter_callback(DBusConnection* /*connection*/,
                                                 DBusMessage* message,
                                                 void* user_data) noexcept {
            auto* self = static_cast<Impl*>(user_data);
            if (!self || !self->lib || !message)
                return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

            const DbusLib& d = *self->lib;
            try {
                // Verify the actual unique sender to prevent spoofed unicast signals.
                const char* sender = d.message_get_sender(message);
                if (!self->portal_unique_owner.empty() &&
                    (!sender || self->portal_unique_owner != sender)) {
                    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
                }

                if (d.message_is_signal(message, kRequestIface, "Response")) {
                    const char* path = d.message_get_path(message);
                    if (path && std::string_view(path).starts_with(kRequestPathPrefix)) {
                        if (self->responses.size() >= kMaxPendingResponses) {
                            self->responses.erase(self->responses.begin());
                        }
                        d.message_ref(message);
                        self->responses[std::string(path)] = DbusMessagePtr(&d, message);
                    }
                    return DBUS_HANDLER_RESULT_HANDLED;
                }

                if (d.message_is_signal(message, kSessionIface, "Closed")) {
                    const char* path = d.message_get_path(message);
                    if (path && path[0] != '\0') {
                        if (!self->session_handle.empty() && self->session_handle == path) {
                            self->session_closed.store(true, std::memory_order_release);
                        } else if (self->closed_session_paths.size() < kMaxClosedSessionPaths) {
                            self->closed_session_paths.emplace(path);
                        }
                    }
                    return DBUS_HANDLER_RESULT_HANDLED;
                }
            } catch (...) {
                // Never propagate exceptions across C D-Bus callbacks.
            }

            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }

        bool is_cancelled(const std::atomic<bool>* cancel_flag) const noexcept {
            return cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire);
        }

        void close_request_path(const std::string& request_path) noexcept {
            if (!conn || !lib || !is_valid_object_path(lib, request_path))
                return;
            DbusMessagePtr msg(
                lib, lib->message_new_method_call(kPortalDest, request_path.c_str(), kRequestIface, "Close"));
            if (!msg)
                return;
            (void) lib->connection_send(conn.get(), msg.get(), nullptr);
            // Bounded non-blocking flush step instead of potentially blocking dbus_connection_flush.
            (void) lib->connection_read_write(conn.get(), 0);
        }

        std::expected<DbusMessagePtr, PortalStartError> send_and_wait_reply(DBusMessage* message,
                                                                            std::chrono::milliseconds timeout,
                                                                            const std::atomic<bool>* cancel_flag) {
            DBusPendingCall* raw_pending = nullptr;
            const int timeout_ms = static_cast<int>(std::clamp<int64_t>(timeout.count(), 100, 60000));
            if (!lib->connection_send_with_reply(conn.get(), message, &raw_pending, timeout_ms) || !raw_pending) {
                return std::unexpected(PortalStartError{
                    .message = "failed to send D-Bus ScreenCast method call",
                    .cancelled = false,
                });
            }
            DbusPendingPtr pending(*lib, raw_pending);

            const auto deadline = Clock::now() + timeout;
            while (!lib->pending_call_get_completed(pending.get())) {
                if (session_closed.load(std::memory_order_acquire)) {
                    return std::unexpected(PortalStartError{
                        .message = "portal session was closed during setup",
                        .cancelled = false,
                    });
                }
                if (is_cancelled(cancel_flag)) {
                    return std::unexpected(PortalStartError{
                        .message = "portal request cancelled",
                        .cancelled = true,
                    });
                }
                const auto now = Clock::now();
                if (now >= deadline) {
                    return std::unexpected(PortalStartError{
                        .message = "timed out waiting for D-Bus portal reply",
                        .cancelled = false,
                    });
                }
                const auto remaining_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                const int slice_ms = static_cast<int>(std::clamp<int64_t>(remaining_ms, 1, kDispatchSliceMs));
                if (!lib->connection_read_write_dispatch(conn.get(), slice_ms) &&
                    !lib->connection_get_is_connected(conn.get())) {
                    return std::unexpected(PortalStartError{
                        .message = "D-Bus session connection closed",
                        .cancelled = false,
                    });
                }
            }

            DbusMessagePtr reply(lib, lib->pending_call_steal_reply(pending.get()));
            if (!reply) {
                return std::unexpected(PortalStartError{
                    .message = "missing D-Bus portal reply",
                    .cancelled = false,
                });
            }
            if (lib->message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_ERROR) {
                return std::unexpected(PortalStartError{
                    .message = message_error_text(*lib, reply.get()),
                    .cancelled = false,
                });
            }
            return reply;
        }

        std::expected<DbusMessagePtr, PortalStartError>
        wait_response_signal(const std::string& request_path,
                             std::chrono::milliseconds timeout,
                             const std::atomic<bool>* cancel_flag) {
            const auto deadline = Clock::now() + timeout;
            for (;;) {
                if (const auto it = responses.find(request_path); it != responses.end()) {
                    DbusMessagePtr signal = std::move(it->second);
                    responses.erase(it);
                    return signal;
                }
                if (session_closed.load(std::memory_order_acquire)) {
                    close_request_path(request_path);
                    return std::unexpected(PortalStartError{
                        .message = "portal session closed while waiting for Response",
                        .cancelled = false,
                    });
                }
                if (is_cancelled(cancel_flag)) {
                    close_request_path(request_path);
                    return std::unexpected(PortalStartError{
                        .message = "portal interaction cancelled",
                        .cancelled = true,
                    });
                }
                const auto now = Clock::now();
                if (now >= deadline) {
                    close_request_path(request_path);
                    return std::unexpected(PortalStartError{
                        .message = "timed out waiting for portal Response signal",
                        .cancelled = false,
                    });
                }
                const auto remaining_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                const int slice_ms = static_cast<int>(std::clamp<int64_t>(remaining_ms, 1, kDispatchSliceMs));
                if (!lib->connection_read_write_dispatch(conn.get(), slice_ms) &&
                    !lib->connection_get_is_connected(conn.get())) {
                    return std::unexpected(PortalStartError{
                        .message = "D-Bus connection lost while waiting for portal Response",
                        .cancelled = false,
                    });
                }
            }
        }

        std::expected<std::string, PortalStartError> extract_request_path(DBusMessage* reply,
                                                                          const std::string& predicted_path) {
            DBusMessageIter iter{};
            if (!lib->message_iter_init(reply, &iter) ||
                lib->message_iter_get_arg_type(&iter) != DBUS_TYPE_OBJECT_PATH) {
                return std::unexpected(PortalStartError{
                    .message = "portal method reply did not return a request object path",
                    .cancelled = false,
                });
            }
            const char* raw_path = nullptr;
            lib->message_iter_get_basic(&iter, &raw_path);
            if (!raw_path) {
                return std::unexpected(PortalStartError{
                    .message = "portal method returned a null request object path",
                    .cancelled = false,
                });
            }
            std::string actual_path(raw_path);
            if (!is_valid_object_path(lib, actual_path)) {
                return std::unexpected(PortalStartError{
                    .message = "portal method returned an invalid request object path",
                    .cancelled = false,
                });
            }
            if (actual_path != predicted_path) {
                responses.erase(predicted_path);
            }
            return actual_path;
        }

        void teardown() noexcept {
            if (!conn || !lib) {
                session_handle.clear();
                responses.clear();
                closed_session_paths.clear();
                return;
            }

            if (is_valid_object_path(lib, session_handle)) {
                DbusMessagePtr close_msg(
                    lib, lib->message_new_method_call(kPortalDest, session_handle.c_str(), kSessionIface, "Close"));
                if (close_msg) {
                    (void) lib->connection_send(conn.get(), close_msg.get(), nullptr);
                    (void) lib->connection_read_write(conn.get(), 10);
                }
            }

            if (filter_installed) {
                lib->connection_remove_filter(conn.get(), &Impl::filter_callback, this);
                filter_installed = false;
            }

            // Closing the private connection automatically removes bus match rules without blocking.
            responses.clear();
            closed_session_paths.clear();
            portal_unique_owner.clear();
            session_handle.clear();
            conn.reset();
        }
    };

    bool portal_service_available() noexcept {
        const DbusLib* lib = dbus_lib();
        if (!lib)
            return false;

        DbusErrorGuard err(*lib);
        DbusPrivateConnection conn(lib, lib->bus_get_private(DBUS_BUS_SESSION, err.get()));
        if (!conn || err.is_set())
            return false;
        lib->connection_set_exit_on_disconnect(conn.get(), 0);

        // First check if org.freedesktop.portal.Desktop currently has an owner.
        {
            DbusMessagePtr msg(lib, lib->message_new_method_call(kDbusDest, kDbusPath, kDbusIface, "NameHasOwner"));
            if (!msg)
                return false;
            const char* name = kPortalDest;
            DBusMessageIter iter{};
            lib->message_iter_init_append(msg.get(), &iter);
            if (!lib->message_iter_append_basic(&iter, DBUS_TYPE_STRING, &name))
                return false;

            err.reset();
            DbusMessagePtr reply(
                lib, lib->connection_send_with_reply_and_block(conn.get(), msg.get(), kAvailabilityTimeoutMs, err.get()));
            if (reply && !err.is_set() && lib->message_get_type(reply.get()) != DBUS_MESSAGE_TYPE_ERROR) {
                DBusMessageIter riter{};
                if (lib->message_iter_init(reply.get(), &riter) &&
                    lib->message_iter_get_arg_type(&riter) == DBUS_TYPE_BOOLEAN) {
                    dbus_bool_t has_owner = 0;
                    lib->message_iter_get_basic(&riter, &has_owner);
                    if (has_owner != 0)
                        return true;
                }
            }
        }

        // Fall back to checking activatable names without spawning the portal daemon.
        {
            DbusMessagePtr msg(
                lib, lib->message_new_method_call(kDbusDest, kDbusPath, kDbusIface, "ListActivatableNames"));
            if (!msg)
                return false;
            err.reset();
            DbusMessagePtr reply(
                lib, lib->connection_send_with_reply_and_block(conn.get(), msg.get(), kAvailabilityTimeoutMs, err.get()));
            if (!reply || err.is_set() || lib->message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_ERROR)
                return false;

            DBusMessageIter riter{};
            if (!lib->message_iter_init(reply.get(), &riter) ||
                lib->message_iter_get_arg_type(&riter) != DBUS_TYPE_ARRAY) {
                return false;
            }
            DBusMessageIter array{};
            lib->message_iter_recurse(&riter, &array);
            while (lib->message_iter_get_arg_type(&array) == DBUS_TYPE_STRING) {
                const char* entry = nullptr;
                lib->message_iter_get_basic(&array, &entry);
                if (entry && std::string_view(entry) == kPortalDest)
                    return true;
                lib->message_iter_next(&array);
            }
        }

        return false;
    }

    PortalScreenCastSession::PortalScreenCastSession()
        : impl_(std::make_unique<Impl>()) {}

    PortalScreenCastSession::~PortalScreenCastSession() noexcept { close(); }

    void PortalScreenCastSession::close() noexcept {
        if (impl_)
            impl_->teardown();
    }

    bool PortalScreenCastSession::is_open() const noexcept {
        return impl_ && impl_->conn && is_valid_object_path(impl_->lib, impl_->session_handle);
    }

    std::string PortalScreenCastSession::restore_token() const { return impl_ ? impl_->restore_token : std::string{}; }

    bool PortalScreenCastSession::poll_session_closed() noexcept {
        if (!impl_ || !impl_->lib || !impl_->conn)
            return true;
        if (impl_->session_closed.load(std::memory_order_acquire))
            return true;
        if (!impl_->lib->connection_get_is_connected(impl_->conn.get())) {
            impl_->session_closed.store(true, std::memory_order_release);
            return true;
        }
        (void) impl_->lib->connection_read_write(impl_->conn.get(), 0);
        while (impl_->lib->connection_dispatch(impl_->conn.get()) == DBUS_DISPATCH_DATA_REMAINS) {
        }
        return impl_->session_closed.load(std::memory_order_acquire);
    }

    std::expected<PortalStreamInfo, PortalStartError>
    PortalScreenCastSession::start(const PortalStartOptions& options) {
        close();

        const DbusLib* lib = dbus_lib();
        if (!lib) {
            return std::unexpected(PortalStartError{
                .message = "libdbus-1.so.3 is unavailable",
                .cancelled = false,
            });
        }

        impl_->lib = lib;
        impl_->restore_token.clear();
        impl_->session_closed.store(false, std::memory_order_release);

        DbusErrorGuard err(*lib);
        impl_->conn = DbusPrivateConnection(lib, lib->bus_get_private(DBUS_BUS_SESSION, err.get()));
        if (!impl_->conn || err.is_set()) {
            return std::unexpected(PortalStartError{
                .message = "failed to connect to session D-Bus: " + err.message(),
                .cancelled = false,
            });
        }
        lib->connection_set_exit_on_disconnect(impl_->conn.get(), 0);

        const char* unique_name = lib->bus_get_unique_name(impl_->conn.get());
        if (!unique_name || unique_name[0] == '\0') {
            close();
            return std::unexpected(PortalStartError{
                .message = "failed to query D-Bus unique connection name",
                .cancelled = false,
            });
        }
        const std::string sanitized_sender = sanitize_sender(unique_name);

        if (!lib->connection_add_filter(impl_->conn.get(), &Impl::filter_callback, impl_.get(), nullptr)) {
            close();
            return std::unexpected(PortalStartError{
                .message = "failed to register D-Bus signal filter",
                .cancelled = false,
            });
        }
        impl_->filter_installed = true;

        err.reset();
        lib->bus_add_match(
            impl_->conn.get(),
            "type='signal',sender='org.freedesktop.portal.Desktop',interface='org.freedesktop.portal.Request',member='Response'",
            err.get());
        if (err.is_set()) {
            const std::string msg = err.message();
            close();
            return std::unexpected(PortalStartError{
                .message = "failed to subscribe to portal Request.Response: " + msg,
                .cancelled = false,
            });
        }
        err.reset();
        lib->bus_add_match(
            impl_->conn.get(),
            "type='signal',sender='org.freedesktop.portal.Desktop',interface='org.freedesktop.portal.Session',member='Closed'",
            err.get());
        if (err.is_set()) {
            const std::string msg = err.message();
            close();
            return std::unexpected(PortalStartError{
                .message = "failed to subscribe to portal Session.Closed: " + msg,
                .cancelled = false,
            });
        }

        uint32_t portal_version = 1;
        uint32_t available_cursor_modes = kPortalCursorHidden | kPortalCursorEmbedded;
        (void) query_property_uint32(*lib, impl_->conn.get(), kScreenCastIface, "version", 2000, portal_version);
        (void) query_property_uint32(
            *lib, impl_->conn.get(), kScreenCastIface, "AvailableCursorModes", 2000, available_cursor_modes);
        impl_->portal_unique_owner = query_portal_unique_owner(*lib, impl_->conn.get(), 2000);

        const auto make_request_path = [&](const std::string& token) {
            return std::string(kRequestPathPrefix) + sanitized_sender + "/" + token;
        };

        // 1. CreateSession
        {
            const std::string handle_token = next_token("dc_cs");
            const std::string session_token = next_token("dc_sess");
            const std::string predicted_path = make_request_path(handle_token);

            DbusMessagePtr msg(
                lib, lib->message_new_method_call(kPortalDest, kPortalPath, kScreenCastIface, "CreateSession"));
            if (!msg) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "failed to allocate CreateSession D-Bus message",
                    .cancelled = false,
                });
            }
            DBusMessageIter iter{};
            lib->message_iter_init_append(msg.get(), &iter);
            {
                ScopedDbusContainer dict(*lib, &iter);
                if (!dict.open(DBUS_TYPE_ARRAY, "{sv}") ||
                    !append_dict_string(*lib, dict.get(), "handle_token", handle_token.c_str()) ||
                    !append_dict_string(*lib, dict.get(), "session_handle_token", session_token.c_str()) ||
                    !dict.close()) {
                    close();
                    return std::unexpected(PortalStartError{
                        .message = "failed to encode CreateSession arguments",
                        .cancelled = false,
                    });
                }
            }

            auto reply = impl_->send_and_wait_reply(msg.get(), options.method_timeout, options.cancel_flag);
            if (!reply) {
                close();
                return std::unexpected(reply.error());
            }
            auto req_path = impl_->extract_request_path(reply->get(), predicted_path);
            if (!req_path) {
                close();
                return std::unexpected(req_path.error());
            }

            auto response = impl_->wait_response_signal(*req_path, options.method_timeout, options.cancel_flag);
            if (!response) {
                close();
                return std::unexpected(response.error());
            }

            DBusMessageIter riter{};
            if (!lib->message_iter_init(response->get(), &riter) ||
                lib->message_iter_get_arg_type(&riter) != DBUS_TYPE_UINT32) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "malformed CreateSession Response signal",
                    .cancelled = false,
                });
            }
            dbus_uint32_t code = 2;
            lib->message_iter_get_basic(&riter, &code);
            if (code != 0) {
                close();
                return std::unexpected(PortalStartError{
                    .message = code == 1 ? "CreateSession cancelled" : "CreateSession rejected by portal",
                    .cancelled = code == 1,
                });
            }

            if (!lib->message_iter_next(&riter) || lib->message_iter_get_arg_type(&riter) != DBUS_TYPE_ARRAY) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "CreateSession Response missing results dictionary",
                    .cancelled = false,
                });
            }

            DBusMessageIter results{};
            lib->message_iter_recurse(&riter, &results);
            while (lib->message_iter_get_arg_type(&results) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter entry{};
                lib->message_iter_recurse(&results, &entry);
                if (lib->message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
                    const char* key = nullptr;
                    lib->message_iter_get_basic(&entry, &key);
                    if (key && std::string_view(key) == "session_handle" && lib->message_iter_next(&entry) &&
                        lib->message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                        DBusMessageIter var{};
                        lib->message_iter_recurse(&entry, &var);
                        const int vtype = lib->message_iter_get_arg_type(&var);
                        if (vtype == DBUS_TYPE_STRING || vtype == DBUS_TYPE_OBJECT_PATH) {
                            const char* raw_handle = nullptr;
                            lib->message_iter_get_basic(&var, &raw_handle);
                            if (raw_handle)
                                impl_->session_handle = raw_handle;
                        }
                    }
                }
                lib->message_iter_next(&results);
            }

            if (!is_valid_object_path(lib, impl_->session_handle)) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "CreateSession returned an invalid session_handle",
                    .cancelled = false,
                });
            }

            if (impl_->closed_session_paths.contains(impl_->session_handle)) {
                impl_->session_closed.store(true, std::memory_order_release);
                close();
                return std::unexpected(PortalStartError{
                    .message = "portal closed session immediately after CreateSession",
                    .cancelled = false,
                });
            }
        }

        // 2. SelectSources
        {
            const std::string handle_token = next_token("dc_ss");
            const std::string predicted_path = make_request_path(handle_token);

            DbusMessagePtr msg(
                lib, lib->message_new_method_call(kPortalDest, kPortalPath, kScreenCastIface, "SelectSources"));
            if (!msg) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "failed to allocate SelectSources D-Bus message",
                    .cancelled = false,
                });
            }

            const char* sess_path = impl_->session_handle.c_str();
            DBusMessageIter iter{};
            lib->message_iter_init_append(msg.get(), &iter);
            bool encoded = lib->message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH, &sess_path) != 0;
            if (encoded) {
                ScopedDbusContainer dict(*lib, &iter);
                encoded = dict.open(DBUS_TYPE_ARRAY, "{sv}") &&
                          append_dict_string(*lib, dict.get(), "handle_token", handle_token.c_str()) &&
                          append_dict_uint32(*lib, dict.get(), "types", select_source_types(options.kind)) &&
                          append_dict_bool(*lib, dict.get(), "multiple", false);

                if (encoded && portal_version >= 2) {
                    const uint32_t cursor_mode = select_cursor_mode(options.embed_cursor, available_cursor_modes);
                    encoded = append_dict_uint32(*lib, dict.get(), "cursor_mode", cursor_mode);
                }
                if (encoded && portal_version >= 4) {
                    encoded = append_dict_uint32(*lib, dict.get(), "persist_mode", kPortalPersistRevoked);
                    if (encoded && !options.restore_token.empty()) {
                        encoded = append_dict_string(*lib, dict.get(), "restore_token", options.restore_token.c_str());
                    }
                }
                if (encoded)
                    encoded = dict.close();
            }

            if (!encoded) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "failed to encode SelectSources arguments",
                    .cancelled = false,
                });
            }

            auto reply = impl_->send_and_wait_reply(msg.get(), options.method_timeout, options.cancel_flag);
            if (!reply) {
                close();
                return std::unexpected(reply.error());
            }
            auto req_path = impl_->extract_request_path(reply->get(), predicted_path);
            if (!req_path) {
                close();
                return std::unexpected(req_path.error());
            }

            auto response = impl_->wait_response_signal(*req_path, options.method_timeout, options.cancel_flag);
            if (!response) {
                close();
                return std::unexpected(response.error());
            }

            DBusMessageIter riter{};
            if (!lib->message_iter_init(response->get(), &riter) ||
                lib->message_iter_get_arg_type(&riter) != DBUS_TYPE_UINT32) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "malformed SelectSources Response signal",
                    .cancelled = false,
                });
            }
            dbus_uint32_t code = 2;
            lib->message_iter_get_basic(&riter, &code);
            if (code != 0) {
                close();
                return std::unexpected(PortalStartError{
                    .message = code == 1 ? "SelectSources cancelled" : "SelectSources rejected by portal",
                    .cancelled = code == 1,
                });
            }
        }

        // 3. Start (interactive picker or automatic restore via restore_token)
        PortalStreamInfo info{};
        {
            const std::string handle_token = next_token("dc_st");
            const std::string predicted_path = make_request_path(handle_token);

            DbusMessagePtr msg(lib, lib->message_new_method_call(kPortalDest, kPortalPath, kScreenCastIface, "Start"));
            if (!msg) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "failed to allocate Start D-Bus message",
                    .cancelled = false,
                });
            }

            const char* sess_path = impl_->session_handle.c_str();
            const char* parent_window = "";
            DBusMessageIter iter{};
            lib->message_iter_init_append(msg.get(), &iter);
            bool encoded = lib->message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH, &sess_path) != 0 &&
                           lib->message_iter_append_basic(&iter, DBUS_TYPE_STRING, &parent_window) != 0;
            if (encoded) {
                ScopedDbusContainer dict(*lib, &iter);
                encoded = dict.open(DBUS_TYPE_ARRAY, "{sv}") &&
                          append_dict_string(*lib, dict.get(), "handle_token", handle_token.c_str()) && dict.close();
            }
            if (!encoded) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "failed to encode Start arguments",
                    .cancelled = false,
                });
            }

            auto reply = impl_->send_and_wait_reply(msg.get(), options.method_timeout, options.cancel_flag);
            if (!reply) {
                close();
                return std::unexpected(reply.error());
            }
            auto req_path = impl_->extract_request_path(reply->get(), predicted_path);
            if (!req_path) {
                close();
                return std::unexpected(req_path.error());
            }

            auto response = impl_->wait_response_signal(*req_path, options.picker_timeout, options.cancel_flag);
            if (!response) {
                close();
                return std::unexpected(response.error());
            }

            DBusMessageIter riter{};
            if (!lib->message_iter_init(response->get(), &riter) ||
                lib->message_iter_get_arg_type(&riter) != DBUS_TYPE_UINT32) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "malformed Start Response signal",
                    .cancelled = false,
                });
            }
            dbus_uint32_t code = 2;
            lib->message_iter_get_basic(&riter, &code);
            if (code != 0) {
                close();
                return std::unexpected(PortalStartError{
                    .message = code == 1 ? "ScreenCast picker cancelled by user" : "ScreenCast Start failed",
                    .cancelled = code == 1,
                });
            }

            if (!lib->message_iter_next(&riter) || lib->message_iter_get_arg_type(&riter) != DBUS_TYPE_ARRAY) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "Start Response missing results dictionary",
                    .cancelled = false,
                });
            }

            bool found_stream = false;
            DBusMessageIter results{};
            lib->message_iter_recurse(&riter, &results);
            while (lib->message_iter_get_arg_type(&results) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter entry{};
                lib->message_iter_recurse(&results, &entry);
                if (lib->message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
                    const char* key = nullptr;
                    lib->message_iter_get_basic(&entry, &key);
                    if (key && lib->message_iter_next(&entry) &&
                        lib->message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                        DBusMessageIter var{};
                        lib->message_iter_recurse(&entry, &var);
                        const std::string_view key_sv(key);

                        if (key_sv == "restore_token" && lib->message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
                            const char* tok = nullptr;
                            lib->message_iter_get_basic(&var, &tok);
                            if (tok) {
                                info.restore_token = tok;
                                impl_->restore_token = tok;
                            }
                        } else if (key_sv == "streams" && lib->message_iter_get_arg_type(&var) == DBUS_TYPE_ARRAY) {
                            DBusMessageIter streams{};
                            lib->message_iter_recurse(&var, &streams);
                            if (lib->message_iter_get_arg_type(&streams) == DBUS_TYPE_STRUCT) {
                                DBusMessageIter st{};
                                lib->message_iter_recurse(&streams, &st);
                                dbus_uint32_t node_id = 0;
                                bool valid_node = false;
                                if (lib->message_iter_get_arg_type(&st) == DBUS_TYPE_UINT32) {
                                    lib->message_iter_get_basic(&st, &node_id);
                                    valid_node = (node_id != 0);
                                }
                                if (valid_node && lib->message_iter_next(&st) &&
                                    lib->message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY) {
                                    info.node_id = node_id;
                                    found_stream = true;
                                    DBusMessageIter props{};
                                    lib->message_iter_recurse(&st, &props);
                                    while (lib->message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
                                        DBusMessageIter pentry{};
                                        lib->message_iter_recurse(&props, &pentry);
                                        if (lib->message_iter_get_arg_type(&pentry) == DBUS_TYPE_STRING) {
                                            const char* pkey = nullptr;
                                            lib->message_iter_get_basic(&pentry, &pkey);
                                            if (pkey && lib->message_iter_next(&pentry) &&
                                                lib->message_iter_get_arg_type(&pentry) == DBUS_TYPE_VARIANT) {
                                                DBusMessageIter pvar{};
                                                lib->message_iter_recurse(&pentry, &pvar);
                                                const std::string_view pkey_sv(pkey);
                                                if (pkey_sv == "size" &&
                                                    lib->message_iter_get_arg_type(&pvar) == DBUS_TYPE_STRUCT) {
                                                    DBusMessageIter sz{};
                                                    lib->message_iter_recurse(&pvar, &sz);
                                                    if (lib->message_iter_get_arg_type(&sz) == DBUS_TYPE_INT32) {
                                                        dbus_int32_t w = 0;
                                                        lib->message_iter_get_basic(&sz, &w);
                                                        if (lib->message_iter_next(&sz) &&
                                                            lib->message_iter_get_arg_type(&sz) == DBUS_TYPE_INT32) {
                                                            dbus_int32_t h = 0;
                                                            lib->message_iter_get_basic(&sz, &h);
                                                            if (w > 0 && h > 0 && w <= kMaxFrameDimension &&
                                                                h <= kMaxFrameDimension) {
                                                                info.width = w;
                                                                info.height = h;
                                                            }
                                                        }
                                                    }
                                                } else if (pkey_sv == "source_type" &&
                                                           lib->message_iter_get_arg_type(&pvar) == DBUS_TYPE_UINT32) {
                                                    dbus_uint32_t stype = 0;
                                                    lib->message_iter_get_basic(&pvar, &stype);
                                                    info.source_type = stype;
                                                } else if (pkey_sv == "id" &&
                                                           lib->message_iter_get_arg_type(&pvar) == DBUS_TYPE_STRING) {
                                                    const char* sid = nullptr;
                                                    lib->message_iter_get_basic(&pvar, &sid);
                                                    if (sid)
                                                        info.stream_id = sid;
                                                }
                                            }
                                        }
                                        lib->message_iter_next(&props);
                                    }
                                }
                            }
                        }
                    }
                }
                lib->message_iter_next(&results);
            }

            if (!found_stream) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "ScreenCast Start returned no valid PipeWire streams",
                    .cancelled = false,
                });
            }
        }

        // 4. OpenPipeWireRemote
        {
            DbusMessagePtr msg(
                lib, lib->message_new_method_call(kPortalDest, kPortalPath, kScreenCastIface, "OpenPipeWireRemote"));
            if (!msg) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "failed to allocate OpenPipeWireRemote D-Bus message",
                    .cancelled = false,
                });
            }

            const char* sess_path = impl_->session_handle.c_str();
            DBusMessageIter iter{};
            lib->message_iter_init_append(msg.get(), &iter);
            bool encoded = lib->message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH, &sess_path) != 0;
            if (encoded) {
                ScopedDbusContainer dict(*lib, &iter);
                encoded = dict.open(DBUS_TYPE_ARRAY, "{sv}") && dict.close();
            }
            if (!encoded) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "failed to encode OpenPipeWireRemote arguments",
                    .cancelled = false,
                });
            }

            auto reply = impl_->send_and_wait_reply(msg.get(), options.method_timeout, options.cancel_flag);
            if (!reply) {
                close();
                return std::unexpected(reply.error());
            }

            DBusMessageIter riter{};
            if (!lib->message_iter_init(reply->get(), &riter) ||
                lib->message_iter_get_arg_type(&riter) != DBUS_TYPE_UNIX_FD) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "OpenPipeWireRemote did not return a PipeWire UNIX fd",
                    .cancelled = false,
                });
            }
            int raw_fd = -1;
            lib->message_iter_get_basic(&riter, &raw_fd);
            info.pipewire_fd = UniqueFd{raw_fd};
            if (!info.pipewire_fd.valid()) {
                close();
                return std::unexpected(PortalStartError{
                    .message = "OpenPipeWireRemote returned an invalid fd",
                    .cancelled = false,
                });
            }
        }

        return info;
    }

} // namespace dcapture::linux_detail

#else

namespace dcapture::linux_detail {

    struct PortalScreenCastSession::Impl {};

    bool portal_service_available() noexcept { return false; }

    PortalScreenCastSession::PortalScreenCastSession()
        : impl_(std::make_unique<Impl>()) {}

    PortalScreenCastSession::~PortalScreenCastSession() noexcept = default;

    std::expected<PortalStreamInfo, PortalStartError>
    PortalScreenCastSession::start(const PortalStartOptions& /*options*/) {
        return std::unexpected(PortalStartError{
            .message = "dcapture was built without D-Bus headers",
            .cancelled = false,
        });
    }

    bool PortalScreenCastSession::poll_session_closed() noexcept { return true; }

    void PortalScreenCastSession::close() noexcept {}

    std::string PortalScreenCastSession::restore_token() const { return {}; }

    bool PortalScreenCastSession::is_open() const noexcept { return false; }

} // namespace dcapture::linux_detail

#endif
