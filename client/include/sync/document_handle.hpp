#pragma once

#include "lotus_core.h"
#include <QByteArrayView>
#include <QString>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lotus_sync {

class LotusCoreException : public std::runtime_error {
public:
    LotusCoreException(LotusCoreErrorCode code, std::string message)
        : std::runtime_error(std::move(message)), m_code(code) {}

    [[nodiscard]] LotusCoreErrorCode code() const noexcept { return m_code; }

private:
    LotusCoreErrorCode m_code;
};

inline std::string getLastErrorDescription(LotusCoreErrorCode code) {
    char buf[512] = {0};
    size_t len = lotus_core_last_error_message(buf, sizeof(buf));
    if (len > 0 && buf[0] != '\0') {
        return std::string(buf);
    }
    return std::string(lotus_core_error_string(code));
}

inline void checkLotusCoreResult(LotusCoreErrorCode code, const char* context) {
    if (code != LOTUS_CORE_OK) {
        throw LotusCoreException(code, std::string(context) + " failed (" +
                                      std::to_string(static_cast<int>(code)) + "): " +
                                      getLastErrorDescription(code));
    }
}

/**
 * Thread-safe, move-only wrapper uniquely owning a Rust LotusCoreDocumentHandle.
 *
 * All operations, including destruction and handle reset, are serialized via
 * an internal mutex. This prevents concurrent execution and use-after-free
 * during teardown.
 */
class SynchronizedDocument {
private:
    explicit SynchronizedDocument(LotusCoreDocumentHandle* raw) noexcept : m_handle(raw) {}

public:
    SynchronizedDocument() noexcept : m_handle(nullptr) {}

    ~SynchronizedDocument() {
        reset();
    }

    SynchronizedDocument(const SynchronizedDocument&) = delete;
    SynchronizedDocument& operator=(const SynchronizedDocument&) = delete;

    SynchronizedDocument(SynchronizedDocument&& other) noexcept {
        std::unique_lock<std::mutex> lock(other.m_mutex);
        m_handle = std::exchange(other.m_handle, nullptr);
    }

    SynchronizedDocument& operator=(SynchronizedDocument&& other) noexcept {
        if (this != &other) {
            std::scoped_lock lock(m_mutex, other.m_mutex);
            if (m_handle) {
                lotus_core_document_destroy(m_handle);
            }
            m_handle = std::exchange(other.m_handle, nullptr);
        }
        return *this;
    }

    static SynchronizedDocument create(uint64_t client_id = 0) {
        LotusCoreDocumentHandle* raw = nullptr;
        LotusCoreErrorCode err = lotus_core_document_create(client_id, &raw);
        checkLotusCoreResult(err, "lotus_core_document_create");
        return SynchronizedDocument(raw);
    }

    static std::shared_ptr<SynchronizedDocument> createShared(uint64_t client_id = 0) {
        return std::make_shared<SynchronizedDocument>(create(client_id));
    }

    static void validateSnapshot(const QByteArray &bytes) {
        checkLotusCoreResult(lotus_core_validate_snapshot(
            reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size())),
            "lotus_core_validate_snapshot");
    }

    static SynchronizedDocument adoptRawOwnership(LotusCoreDocumentHandle* raw) noexcept {
        return SynchronizedDocument(raw);
    }

    void reset() noexcept {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_handle) {
            LotusCoreDocumentHandle* raw = m_handle;
            m_handle = nullptr;
            lotus_core_document_destroy(raw);
        }
    }

    [[nodiscard]] bool isValid() const noexcept {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_handle != nullptr;
    }

    explicit operator bool() const noexcept {
        return isValid();
    }

    [[nodiscard]] uint64_t clientId() const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        uint64_t cid = 0;
        LotusCoreErrorCode err = lotus_core_document_client_id(m_handle, &cid);
        checkLotusCoreResult(err, "lotus_core_document_client_id");
        return cid;
    }

    void insertText(std::string_view branch, uint32_t index, std::string_view chunk) {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        std::string branch_str(branch);
        LotusCoreErrorCode err = lotus_core_document_insert_text(
            m_handle, branch_str.c_str(), index, chunk.data(), chunk.size());
        checkLotusCoreResult(err, "lotus_core_document_insert_text");
    }

    void deleteText(std::string_view branch, uint32_t index, uint32_t len) {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        std::string branch_str(branch);
        LotusCoreErrorCode err =
            lotus_core_document_delete_text(m_handle, branch_str.c_str(), index, len);
        checkLotusCoreResult(err, "lotus_core_document_delete_text");
    }

    void applyLocalEdit(uint32_t index, uint32_t removed, std::string_view inserted,
                        std::string_view branch = "default") {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        const std::string name(branch);
        checkLotusCoreResult(lotus_core_document_apply_local_edit(
            m_handle, name.c_str(), index, removed, inserted.data(), inserted.size()),
            "lotus_core_document_apply_local_edit");
    }

    void applyLocalEdits(const std::vector<LotusCoreTextEdit> &edits) {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        checkLotusCoreResult(lotus_core_document_apply_local_edits(m_handle, "default", edits.data(), edits.size()),
                              "lotus_core_document_apply_local_edits");
    }

    [[nodiscard]] bool undoLocal(std::string_view branch = "default") {
        return localHistoryStep(branch, false);
    }

    [[nodiscard]] bool redoLocal(std::string_view branch = "default") {
        return localHistoryStep(branch, true);
    }

    [[nodiscard]] std::vector<uint8_t> createTextAnchor(uint32_t index, bool associateBefore = false,
                                                        std::string_view branch = "default") const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        const std::string name(branch);
        LotusCoreByteBuffer anchor{};
        const auto release = [](LotusCoreByteBuffer* buffer) { lotus_core_byte_buffer_free(buffer); };
        const std::unique_ptr<LotusCoreByteBuffer, decltype(release)> guard(&anchor, release);
        checkLotusCoreResult(lotus_core_document_create_text_anchor(
            m_handle, name.c_str(), index, associateBefore, &anchor),
            "lotus_core_document_create_text_anchor");
        return {anchor.data, anchor.data + anchor.length};
    }

    [[nodiscard]] std::optional<uint32_t> resolveTextAnchor(const std::vector<uint8_t>& encoded,
                                                            std::string_view branch = "default") const {
        if (encoded.empty()) return std::nullopt;
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        const std::string name(branch);
        uint32_t position = 0;
        uint8_t resolved = 0;
        checkLotusCoreResult(lotus_core_document_resolve_text_anchor(
            m_handle, name.c_str(), encoded.data(), encoded.size(), &position, &resolved),
            "lotus_core_document_resolve_text_anchor");
        return resolved ? std::optional(position) : std::nullopt;
    }

    [[nodiscard]] std::string getText(std::string_view branch = "default") const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        std::string branch_str(branch);
        LotusCoreStringBuffer buf{nullptr, 0, 0};
        LotusCoreErrorCode err =
            lotus_core_document_get_text(m_handle, branch_str.c_str(), &buf);
        checkLotusCoreResult(err, "lotus_core_document_get_text");

        std::string res;
        if (buf.data && buf.length > 0) {
            res.assign(buf.data, buf.length);
        }
        lotus_core_string_buffer_free(&buf);
        return res;
    }

    [[nodiscard]] uint32_t getTextLength(std::string_view branch = "default") const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        std::string branch_str(branch);
        uint32_t len = 0;
        LotusCoreErrorCode err =
            lotus_core_document_get_text_length(m_handle, branch_str.c_str(), &len);
        checkLotusCoreResult(err, "lotus_core_document_get_text_length");
        return len;
    }

    [[nodiscard]] std::vector<uint8_t> stateVector() const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        LotusCoreByteBuffer buf{nullptr, 0, 0};
        LotusCoreErrorCode err = lotus_core_document_state_vector(m_handle, &buf);
        checkLotusCoreResult(err, "lotus_core_document_state_vector");

        std::vector<uint8_t> res;
        if (buf.data && buf.length > 0) {
            res.assign(buf.data, buf.data + buf.length);
        }
        lotus_core_byte_buffer_free(&buf);
        return res;
    }

    [[nodiscard]] std::vector<uint8_t> encodeUpdate(
        const std::vector<uint8_t>& state_vector = {}) const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        LotusCoreByteBuffer buf{nullptr, 0, 0};
        const uint8_t* sv_ptr = state_vector.empty() ? nullptr : state_vector.data();
        size_t sv_len = state_vector.size();

        LotusCoreErrorCode err =
            lotus_core_document_encode_update(m_handle, sv_ptr, sv_len, &buf);
        checkLotusCoreResult(err, "lotus_core_document_encode_update");

        std::vector<uint8_t> res;
        if (buf.data && buf.length > 0) {
            res.assign(buf.data, buf.data + buf.length);
        }
        lotus_core_byte_buffer_free(&buf);
        return res;
    }

    void applyUpdate(const std::vector<uint8_t>& update_data) {
        if (update_data.empty()) {
            return;
        }
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        LotusCoreErrorCode err =
            lotus_core_document_apply_update(m_handle, update_data.data(), update_data.size());
        checkLotusCoreResult(err, "lotus_core_document_apply_update");
    }

    // The callback owns an isolated candidate until durable persistence succeeds.
    // It must not reenter this document or retain the candidate beyond the callback.
    template <typename Fn>
    bool mutateAndCommit(Fn&& commit) {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        uint64_t client_id = 0;
        checkLotusCoreResult(lotus_core_document_client_id(m_handle, &client_id),
                              "lotus_core_document_client_id");
        LotusCoreByteBuffer snapshot{nullptr, 0, 0};
        checkLotusCoreResult(lotus_core_document_encode_update(m_handle, nullptr, 0, &snapshot),
                              "lotus_core_document_encode_update");
        auto release_snapshot = [](LotusCoreByteBuffer* buffer) { lotus_core_byte_buffer_free(buffer); };
        const std::unique_ptr<LotusCoreByteBuffer, decltype(release_snapshot)> guard(&snapshot, release_snapshot);
        auto candidate = create(client_id);
        checkLotusCoreResult(lotus_core_document_apply_update(candidate.m_handle, snapshot.data, snapshot.length),
                              "lotus_core_document_apply_update");
        if (!std::forward<Fn>(commit)(candidate)) return false;
        std::swap(m_handle, candidate.m_handle);
        return true;
    }

    [[nodiscard]] std::vector<uint8_t> editText(uint32_t index, uint32_t removed,
                                              std::string_view inserted,
                                              std::string_view branch = "default") {
        if (removed == 0 && inserted.empty()) return {};
        std::vector<uint8_t> delta;
        mutateAndCommit([&](SynchronizedDocument &candidate) {
            const auto state = candidate.stateVector();
            if (removed > 0) candidate.deleteText(branch, index, removed);
            if (!inserted.empty()) candidate.insertText(branch, index, inserted);
            delta = candidate.encodeUpdate(state);
            return true;
        });
        return delta;
    }

    [[nodiscard]] std::vector<uint8_t> replaceText(std::string_view text,
                                                  std::string_view branch = "default", bool trackLocal = false) {
        if (text.size() > static_cast<size_t>(std::numeric_limits<qsizetype>::max())) {
            throw LotusCoreException(LOTUS_CORE_ERR_INVALID_ARGUMENT, "Text is too large");
        }
        const QByteArrayView bytes(text.data(), static_cast<qsizetype>(text.size()));
        if (!bytes.isValidUtf8()) {
            throw LotusCoreException(LOTUS_CORE_ERR_INVALID_UTF8, "Replacement text is not valid UTF-8");
        }
        const QString after = QString::fromUtf8(bytes);
        if (after.size() > std::numeric_limits<uint32_t>::max()) {
            throw LotusCoreException(LOTUS_CORE_ERR_INVALID_ARGUMENT, "Text exceeds the UTF-16 index limit");
        }
        std::vector<uint8_t> delta;
        const auto replace = [&](SynchronizedDocument &candidate) {
            const std::string current = candidate.getText(branch);
            if (current == text) return false;
            const QString before = QString::fromUtf8(current.data(), static_cast<qsizetype>(current.size()));
            qsizetype prefix = 0;
            while (prefix < before.size() && prefix < after.size() && before.at(prefix) == after.at(prefix)) ++prefix;
            if (prefix < before.size() && before.at(prefix).isLowSurrogate()) --prefix;
            qsizetype suffix = 0;
            while (suffix < before.size() - prefix && suffix < after.size() - prefix
                   && before.at(before.size() - suffix - 1) == after.at(after.size() - suffix - 1)) ++suffix;
            if (suffix > 0 && before.at(before.size() - suffix).isLowSurrogate()) --suffix;
            const auto state = candidate.stateVector();
            const auto removed = static_cast<uint32_t>(before.size() - prefix - suffix);
            const QByteArray inserted = after.mid(prefix, after.size() - prefix - suffix).toUtf8();
            const auto chunk = std::string_view(inserted.constData(), static_cast<size_t>(inserted.size()));
            if (trackLocal) {
                candidate.applyLocalEdit(static_cast<uint32_t>(prefix), removed, chunk, branch);
            } else {
                if (removed > 0) candidate.deleteText(branch, static_cast<uint32_t>(prefix), removed);
                if (!chunk.empty()) candidate.insertText(branch, static_cast<uint32_t>(prefix), chunk);
            }
            delta = candidate.encodeUpdate(state);
            return true;
        };
        if (trackLocal) replace(*this);
        else mutateAndCommit(replace);
        return delta;
    }

    template <typename Fn>
    auto withHandle(Fn&& fn) const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        return fn(m_handle);
    }

private:
    friend class SynchronizedAwareness;

    bool localHistoryStep(std::string_view branch, bool redo) {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        const std::string name(branch);
        uint8_t changed = 0;
        checkLotusCoreResult(lotus_core_document_local_history_step(m_handle, name.c_str(), redo, &changed),
                              "lotus_core_document_local_history_step");
        return changed != 0;
    }

    void ensureValid() const {
        if (!m_handle) {
            throw std::logic_error("Attempted operation on null or destroyed document handle");
        }
    }

    mutable std::mutex m_mutex;
    LotusCoreDocumentHandle* m_handle = nullptr;
};

/**
 * Thread-safe wrapper for presence and awareness state.
 */
class SynchronizedAwareness {
private:
    explicit SynchronizedAwareness(LotusCoreAwarenessHandle* raw) noexcept : m_handle(raw) {}

public:
    SynchronizedAwareness() noexcept : m_handle(nullptr) {}

    ~SynchronizedAwareness() {
        reset();
    }

    SynchronizedAwareness(const SynchronizedAwareness&) = delete;
    SynchronizedAwareness& operator=(const SynchronizedAwareness&) = delete;

    SynchronizedAwareness(SynchronizedAwareness&& other) noexcept {
        std::unique_lock<std::mutex> lock(other.m_mutex);
        m_handle = std::exchange(other.m_handle, nullptr);
    }

    SynchronizedAwareness& operator=(SynchronizedAwareness&& other) noexcept {
        if (this != &other) {
            std::scoped_lock lock(m_mutex, other.m_mutex);
            if (m_handle) {
                lotus_core_awareness_destroy(m_handle);
            }
            m_handle = std::exchange(other.m_handle, nullptr);
        }
        return *this;
    }

    static SynchronizedAwareness create(const SynchronizedDocument& doc) {
        std::unique_lock<std::mutex> lock(doc.m_mutex);
        doc.ensureValid();
        LotusCoreAwarenessHandle* raw = nullptr;
        LotusCoreErrorCode err = lotus_core_awareness_create(doc.m_handle, &raw);
        checkLotusCoreResult(err, "lotus_core_awareness_create");
        return SynchronizedAwareness(raw);
    }

    void reset() noexcept {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_handle) {
            LotusCoreAwarenessHandle* raw = m_handle;
            m_handle = nullptr;
            lotus_core_awareness_destroy(raw);
        }
    }

    [[nodiscard]] bool isValid() const noexcept {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_handle != nullptr;
    }

    [[nodiscard]] uint64_t clientId() const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        uint64_t cid = 0;
        LotusCoreErrorCode err = lotus_core_awareness_client_id(m_handle, &cid);
        checkLotusCoreResult(err, "lotus_core_awareness_client_id");
        return cid;
    }

    void setLocalState(std::string_view json_state) {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        LotusCoreErrorCode err = lotus_core_awareness_set_local_state(
            m_handle, json_state.data(), json_state.size());
        checkLotusCoreResult(err, "lotus_core_awareness_set_local_state");
    }

    [[nodiscard]] std::string getLocalState() const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        LotusCoreStringBuffer buf{nullptr, 0, 0};
        LotusCoreErrorCode err = lotus_core_awareness_get_local_state(m_handle, &buf);
        checkLotusCoreResult(err, "lotus_core_awareness_get_local_state");

        std::string res;
        if (buf.data && buf.length > 0) {
            res.assign(buf.data, buf.length);
        }
        lotus_core_string_buffer_free(&buf);
        return res;
    }

    [[nodiscard]] std::string stateForClient(uint64_t client_id) const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        LotusCoreStringBuffer buf{nullptr, 0, 0};
        LotusCoreErrorCode err =
            lotus_core_awareness_get_state_for_client(m_handle, client_id, &buf);
        checkLotusCoreResult(err, "lotus_core_awareness_get_state_for_client");

        std::string res;
        if (buf.data && buf.length > 0) {
            res.assign(buf.data, buf.length);
        }
        lotus_core_string_buffer_free(&buf);
        return res;
    }

    [[nodiscard]] std::vector<uint8_t> encodeUpdate() const {
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        LotusCoreByteBuffer buf{nullptr, 0, 0};
        LotusCoreErrorCode err = lotus_core_awareness_encode_update(m_handle, &buf);
        checkLotusCoreResult(err, "lotus_core_awareness_encode_update");

        std::vector<uint8_t> res;
        if (buf.data && buf.length > 0) {
            res.assign(buf.data, buf.data + buf.length);
        }
        lotus_core_byte_buffer_free(&buf);
        return res;
    }

    void applyUpdate(const std::vector<uint8_t>& update_data) {
        if (update_data.empty()) {
            return;
        }
        std::unique_lock<std::mutex> lock(m_mutex);
        ensureValid();
        LotusCoreErrorCode err =
            lotus_core_awareness_apply_update(m_handle, update_data.data(), update_data.size());
        checkLotusCoreResult(err, "lotus_core_awareness_apply_update");
    }

private:
    void ensureValid() const {
        if (!m_handle) {
            throw std::logic_error("Attempted operation on null or destroyed awareness handle");
        }
    }

    mutable std::mutex m_mutex;
    LotusCoreAwarenessHandle* m_handle = nullptr;
};

// Aliases for compatibility
using DocumentHandle = SynchronizedDocument;
using AwarenessHandle = SynchronizedAwareness;

} // namespace lotus_sync
