#pragma once
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Storage.Streams.h>
#include <optional>
#include <cstring>
#include <span>
#include <memory>
#include <future>
#include <mutex>
#include <limits>

namespace Nebula {
// Calls are serialized by the owning media thread. WinRT completion events
// arrive on worker threads. Do not block a WebCore/UI thread on the future.
class SourceBuffer {
    using Native = winrt::Windows::Media::Core::MseSourceBuffer;
    using Events = winrt::Windows::Media::Core::IMseSourceBuffer;
    using Time = winrt::Windows::Foundation::TimeSpan;
    using Bytes = winrt::Windows::Storage::Streams::Buffer;
public:
    enum class Result { Updated, Aborted, Error };
private:
    struct Pending {
        std::mutex lock;
        std::optional<std::promise<Result>> operation;
        Bytes data{nullptr};
        Result result = Result::Updated;

        std::future<Result> begin(Bytes bytes) {
            std::lock_guard guard(lock);
            if (operation) throw winrt::hresult_illegal_method_call();
            data = std::move(bytes);
            result = Result::Updated;
            return operation.emplace().get_future();
        }

        void setResult(Result outcome) {
            std::lock_guard guard(lock);
            if (operation) result = outcome;
        }

        void finish() {
            std::lock_guard guard(lock);
            if (!operation) return;
            data = nullptr;
            operation->set_value(result);
            operation.reset();
        }
    };
    Native native;
    std::shared_ptr<Pending> state = std::make_shared<Pending>();
    Events::ErrorOccurred_revoker error;
    Events::Aborted_revoker aborted;
    Events::UpdateEnded_revoker ended;

    template<typename F>
    std::future<Result> start(Bytes bytes, F action) {
        auto completion = state->begin(bytes);
        try { action(); }
        catch (...) {
            state->setResult(Result::Error);
            state->finish();
            throw;
        }
        return completion;
    }
public:
    explicit SourceBuffer(Native buffer) : native(std::move(buffer)) {
        error = native.ErrorOccurred(winrt::auto_revoke, [pending = state](auto&&, auto&&) {
            pending->setResult(Result::Error);
        });
        aborted = native.Aborted(winrt::auto_revoke, [pending = state](auto&&, auto&&) {
            pending->setResult(Result::Aborted);
        });
        ended = native.UpdateEnded(winrt::auto_revoke, [pending = state](auto&&, auto&&) {
            pending->finish();
        });
    }
    ~SourceBuffer() {
        state->setResult(Result::Aborted);
        state->finish();
    }
    SourceBuffer(const SourceBuffer&) = delete;
    SourceBuffer& operator=(const SourceBuffer&) = delete;

    [[nodiscard]] std::future<Result> append(std::span<const uint8_t> data) {
        if (data.empty() || data.size() > (std::numeric_limits<uint32_t>::max)())
            throw winrt::hresult_invalid_argument();
        Bytes bytes(static_cast<uint32_t>(data.size()));
        std::memcpy(bytes.data(), data.data(), data.size());
        bytes.Length(bytes.Capacity());
        return start(bytes, [&] { native.AppendBuffer(bytes); });
    }
    [[nodiscard]] std::future<Result> remove(Time startTime, Time endTime) {
        if (startTime.count() < 0 || startTime >= endTime) throw winrt::hresult_invalid_argument();
        return start(nullptr, [&] { native.Remove(startTime, endTime); });
    }
    void abort() { native.Abort(); }
    auto buffered() const { return native.Buffered(); }
};
}
