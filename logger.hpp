#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include <typeinfo>
#include <iostream>
#include <cassert>

namespace util {

// Log levels
enum class LogLevel : int {
    TRACE = 0,
    DEBUG = 1,
    INFO  = 2,
    WARN  = 3,
    ERROR = 4,
    FATAL = 5
};

// Format types for sinks
enum class FormatType {
    TEXT,
    JSON,
    CSV
};

// What to do with a new message when the queue is full
enum class OverflowPolicy {
    BLOCK,  // Wait for a free place: no message is lost
    DROP    // Discard the new message: the caller never waits (see dropped_count())
};

// Sampling strategies
enum class SamplingType {
    NONE,
    RANDOM,    
    EVERY_NTH
};

// Level metadata for formatting
struct LevelMetadata {
    std::string_view name;
    std::string_view color_code;
    int priority;
};

inline const LevelMetadata& get_level_metadata(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::TRACE: {
            static const LevelMetadata metadata{"TRACE", "\x1b[90m", 0};
            return metadata;
        }
        case LogLevel::DEBUG: {
            static const LevelMetadata metadata{"DEBUG", "\x1b[36m", 1};
            return metadata;
        }
        case LogLevel::INFO: {
            static const LevelMetadata metadata{"INFO", "\x1b[32m", 2};
            return metadata;
        }
        case LogLevel::WARN: {
            static const LevelMetadata metadata{"WARN", "\x1b[33m", 3};
            return metadata;
        }
        case LogLevel::ERROR: {
            static const LevelMetadata metadata{"ERROR", "\x1b[31m", 4};
            return metadata;
        }
        case LogLevel::FATAL: {
            static const LevelMetadata metadata{"FATAL", "\x1b[35m", 5};
            return metadata;
        }
    }
    static const LevelMetadata unknown{"UNKNOWN", "", -1};
    return unknown;
}

inline constexpr std::string_view color_reset() noexcept { 
    return "\x1b[0m"; 
}

// Sampling configuration
struct SamplingConfig {
    SamplingType type = SamplingType::NONE;
    double rate = 1.0;           
    uint32_t every_nth = 1;      
    LogLevel min_level = LogLevel::TRACE;  // Apply only to this level and above
    
    SamplingConfig() = default;
    SamplingConfig(SamplingType t, double r, LogLevel lvl = LogLevel::TRACE) 
        : type(t), rate(r), min_level(lvl) {}
    SamplingConfig(SamplingType t, uint32_t n, LogLevel lvl = LogLevel::TRACE) 
        : type(t), every_nth(n), min_level(lvl) {}
};

// Typed field value that can hold different types.
// Text is always copied: the record is written later, by another thread.
using FieldValue = std::variant<
    int, int64_t, uint32_t, uint64_t,
    float, double, 
    bool, 
    std::string
>;

// Converts any number, bool or text, string literals included, to a FieldValue
template<typename T>
FieldValue make_field_value(T&& value) {
    using D = std::decay_t<T>;
    if constexpr (std::is_same_v<D, FieldValue> || std::is_same_v<D, std::string>) {
        return FieldValue(std::forward<T>(value));
    } else if constexpr (std::is_same_v<D, bool>) {
        return FieldValue(value);
    } else if constexpr (std::is_same_v<D, char>) {
        return FieldValue(std::string(1, value));
    } else if constexpr (std::is_integral_v<D>) {
        // The size decides, because long and long long differ between systems
        if constexpr (std::is_signed_v<D>) {
            return FieldValue(static_cast<std::conditional_t<sizeof(D) <= sizeof(int), int, int64_t>>(value));
        } else {
            return FieldValue(static_cast<std::conditional_t<sizeof(D) <= sizeof(uint32_t), uint32_t, uint64_t>>(value));
        }
    } else if constexpr (std::is_same_v<D, float>) {
        return FieldValue(value);
    } else if constexpr (std::is_floating_point_v<D>) {
        return FieldValue(static_cast<double>(value));
    } else {
        static_assert(std::is_convertible_v<const D&, std::string_view>,
                      "A field must be a number, a bool or a text");
        if constexpr (std::is_pointer_v<std::remove_cvref_t<T>>) {
            if (value == nullptr) return FieldValue(std::string("null"));
        }
        return FieldValue(std::string(std::string_view(value)));
    }
}

inline std::string escape_json_string(std::string_view input) {
    std::string result;
    result.reserve(input.size() + 8);
    
    for (char c : input) {
        switch (c) {
            case '"':  result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b";  break;
            case '\f': result += "\\f";  break;
            case '\n': result += "\\n";  break;
            case '\r': result += "\\r";  break;
            case '\t': result += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    result += std::format("\\u{:04x}", static_cast<unsigned int>(c));
                } else {
                    result += c;
                }
                break;
        }
    }
    
    return result;
}

inline std::string escape_csv_string(std::string_view input) {
    std::string result;
    result.reserve(input.size() + 8);
    
    for (char c : input) {
        if (c == '"') {
            result += "\"\"";  // Escape quotes in CSV
        } else {
            result += c;
        }
    }
    
    return result;
}

// One record must stay on one line. Without this, a text with a new line can create
// a line that looks like a real log entry, and terminal codes can hide other entries.
inline std::string escape_text(std::string_view input) {
    const auto is_control = [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return (byte < 0x20 && c != '\t') || byte == 0x7f;
    };
    // Almost all texts need no change
    if (std::ranges::none_of(input, is_control)) return std::string(input);
    
    std::string result;
    result.reserve(input.size() + 8);
    
    for (char c : input) {
        if (c == '\n') {
            result += "\\n";
        } else if (c == '\r') {
            result += "\\r";
        } else if (is_control(c)) {
            result += std::format("\\x{:02x}", static_cast<unsigned int>(static_cast<unsigned char>(c)));
        } else {
            result += c;
        }
    }
    
    return result;
}

// Helper to convert FieldValue to string for TEXT and CSV formats
inline std::string field_value_to_string(const FieldValue& value) {
    return std::visit([](const auto& v) -> std::string {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, std::string>) {
            return v;
        } else if constexpr (std::is_same_v<T, bool>) {
            return v ? "true" : "false";
        } else {
            return std::to_string(v);
        }
    }, value);
}

// Helper to convert FieldValue to JSON string
inline std::string field_value_to_json(const FieldValue& value) {
    return std::visit([](const auto& v) -> std::string {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, std::string>) {
            return "\"" + escape_json_string(v) + "\"";
        } else if constexpr (std::is_same_v<T, bool>) {
            return v ? "true" : "false";
        } else {
            if constexpr (std::is_floating_point_v<T>) {
                if (!std::isfinite(v)) return "null";  // JSON has no NaN and no infinity
            }
            return std::to_string(v);
        }
    }, value);
}

// Log record for one log event
struct LogRecord {
    LogLevel level;
    std::variant<std::string, std::string_view> message; // Zero-copy optimization
    std::map<std::string, std::string> tags;
    std::map<std::string, FieldValue> fields;
    std::chrono::system_clock::time_point timestamp;
    std::thread::id thread_id;
    bool use_json = false;
    SamplingConfig sampling;
    
    LogRecord(LogLevel lvl, std::string msg) 
        : level(lvl)
        , message(std::move(msg))
        , timestamp(std::chrono::system_clock::now())
        , thread_id(std::this_thread::get_id())
    {}
    
    LogRecord(LogLevel lvl, std::string_view msg) 
        : level(lvl)
        , message(msg)
        , timestamp(std::chrono::system_clock::now())
        , thread_id(std::this_thread::get_id())
    {}
    
    std::string get_message_string() const {
        return std::visit([](const auto& msg) -> std::string {
            return std::string(msg);
        }, message);
    }
    
    // TODO: Add LogRecord pooling for better performance
};

using LogSink = std::function<void(const std::string&)>;

// Sink with format specification
struct FormattedSink {
    std::function<void(const std::string&)> sink_fn;
    FormatType format_type;
    
    FormattedSink(std::function<void(const std::string&)> fn, FormatType fmt)
        : sink_fn(std::move(fn)), format_type(fmt) {}
};

// Forward declaration for template
template<LogLevel CompileTimeMinLevel>
class Logger;

template<LogLevel CompileTimeMinLevel>
class LogEntryBuilder;

// RAII Performance Profiler
template<LogLevel CompileTimeMinLevel>
class ProfileTimer {
public:
    ProfileTimer(Logger<CompileTimeMinLevel>* logger, LogLevel level, std::string operation)
        : logger_(logger)
        , level_(level)
        , operation_(std::move(operation))
        , start_(std::chrono::steady_clock::now())
    {}
    
    // Support chaining like normal log entries
    ProfileTimer&& tag(const std::string& key, const std::string& value) && {
        tags_[key] = value;
        return std::move(*this);
    }
    
    template<typename T>
    ProfileTimer&& field(const std::string& key, T&& value) && {
        fields_[key] = make_field_value(std::forward<T>(value));
        return std::move(*this);
    }
    
    // Lvalue versions for when ProfileTimer is stored in a variable
    ProfileTimer& tag(const std::string& key, const std::string& value) & {
        tags_[key] = value;
        return *this;
    }
    
    template<typename T>
    ProfileTimer& field(const std::string& key, T&& value) & {
        fields_[key] = make_field_value(std::forward<T>(value));
        return *this;
    }
    
    ~ProfileTimer() {
        if (logger_ == nullptr || !logger_->is_enabled(level_)) return;
        
        auto duration = std::chrono::steady_clock::now() - start_;
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(duration);
        
        // Create log entry with profiling info
        LogEntryBuilder<CompileTimeMinLevel> entry(logger_, level_,
            std::format("Operation '{}' completed in {}ms", operation_, ms.count()));
        
        // Apply accumulated tags and fields
        for (const auto& [k, v] : tags_) {
            entry.tag(k, v);
        }
        for (const auto& [k, v] : fields_) {
            entry.field(k, v);
        }
        
        entry.field("duration_ms", static_cast<int64_t>(ms.count()))
             .field("operation_name", operation_)
             .tag("profiler", "auto");
    }
    
    // Non-copyable, movable
    ProfileTimer(const ProfileTimer&) = delete;
    ProfileTimer& operator=(const ProfileTimer&) = delete;
    ProfileTimer(ProfileTimer&& other) noexcept
        : logger_(other.logger_)
        , level_(other.level_)
        , operation_(std::move(other.operation_))
        , start_(other.start_)
        , tags_(std::move(other.tags_))
        , fields_(std::move(other.fields_))
    {
        other.logger_ = nullptr;  // Prevent double logging
    }
    ProfileTimer& operator=(ProfileTimer&&) = delete;

private:
    Logger<CompileTimeMinLevel>* logger_;
    LogLevel level_;
    std::string operation_;
    std::chrono::steady_clock::time_point start_;
    std::map<std::string, std::string> tags_;
    std::map<std::string, FieldValue> fields_;
};

// Tags that apply while this object exists, only to the messages of the thread that created it.
// The thread keeps a weak reference: when the object is destroyed, its tags stop applying.
template<LogLevel CompileTimeMinLevel>
class ScopedTags {
public:
    ScopedTags(const Logger<CompileTimeMinLevel>* logger, std::map<std::string, std::string> tags)
        : scope_(std::make_shared<const Scope>(logger, std::move(tags))) {
        remove_closed_scopes();
        thread_scopes().push_back(scope_);
    }
    
    // Non-copyable, movable
    ScopedTags(const ScopedTags&) = delete;
    ScopedTags& operator=(const ScopedTags&) = delete;
    ScopedTags(ScopedTags&&) noexcept = default;
    ScopedTags& operator=(ScopedTags&&) = delete;
    
    // Adds the tags of the open scopes of this thread: the innermost wins
    static void apply(const Logger<CompileTimeMinLevel>* logger, std::map<std::string, std::string>& tags) {
        if (thread_scopes().empty()) return;
        remove_closed_scopes();
        for (const auto& weak_scope : thread_scopes()) {
            const auto scope = weak_scope.lock();
            if (!scope || scope->logger != logger) continue;
            for (const auto& [key, value] : scope->tags) {
                tags[key] = value;
            }
        }
    }

private:
    struct Scope {
        const Logger<CompileTimeMinLevel>* logger;
        std::map<std::string, std::string> tags;
        
        Scope(const Logger<CompileTimeMinLevel>* l, std::map<std::string, std::string> t)
            : logger(l), tags(std::move(t)) {}
    };
    
    static std::vector<std::weak_ptr<const Scope>>& thread_scopes() {
        static thread_local std::vector<std::weak_ptr<const Scope>> scopes;
        return scopes;
    }
    
    static void remove_closed_scopes() {
        std::erase_if(thread_scopes(), [](const auto& scope) { return scope.expired(); });
    }
    
    std::shared_ptr<const Scope> scope_;
};

// Builder pattern for constructing log entries with optional tags and fields
template<LogLevel CompileTimeMinLevel>
class LogEntryBuilder {
public:
    LogEntryBuilder(Logger<CompileTimeMinLevel>* logger, LogLevel level, std::string message) 
        : logger_(logger)
        , record_(level, std::move(message))
    {}
    
    // Add a string tag to this log entry
    LogEntryBuilder& tag(const std::string& key, const std::string& value) {
        record_.tags.emplace(key, value);
        return *this;
    }
    
    // Add a typed field to this log entry
    template<typename T>
    LogEntryBuilder& field(const std::string& key, T&& value) {
        record_.fields.emplace(key, make_field_value(std::forward<T>(value)));
        return *this;
    }
    
    LogEntryBuilder& exception(const std::exception& e) {
        try {
            return field("exception_type", std::string(typeid(e).name()))
                   .field("exception_message", std::string(e.what()))
                   .tag("has_exception", "true");
        } catch (...) {
            return field("exception_message", std::string("Exception details unavailable"))
                   .tag("exception_status", "serialization_failed");
        }
    }
    
    LogEntryBuilder& exception(const std::exception* e) {
        if (e != nullptr) {
            return exception(*e);
        }
        return field("exception", std::string("nullptr"))
               .tag("exception_status", "null_pointer");
    }
    
    LogEntryBuilder& exception(std::nullptr_t) {
        return field("exception", std::string("nullptr"))
               .tag("exception_status", "explicit_null");
    }
    
    // For derived exception types
    template<typename ExceptionType>
    LogEntryBuilder& exception(const ExceptionType& e, 
                              std::enable_if_t<std::is_base_of_v<std::exception, ExceptionType>>* = nullptr) {
        return exception(static_cast<const std::exception&>(e));
    }
    
    // Force this message to be formatted as JSON
    LogEntryBuilder& json() {
        record_.use_json = true;
        return *this;
    }
    
    // Add random sampling to this message
    LogEntryBuilder& sample(double rate, LogLevel min_level = LogLevel::TRACE) {
        record_.sampling = SamplingConfig(SamplingType::RANDOM, rate, min_level);
        return *this;
    }
    
    // Add every-nth sampling to this message
    LogEntryBuilder& every_nth(uint32_t n, LogLevel min_level = LogLevel::TRACE) {
        record_.sampling = SamplingConfig(SamplingType::EVERY_NTH, n, min_level);
        return *this;
    }
    
    // Destructor automatically emits the log record
    ~LogEntryBuilder() {
        if (logger_ != nullptr) {
            logger_->enqueue_log_record(std::move(record_));
        }
    }
    
    // Non-copyable, movable
    LogEntryBuilder(const LogEntryBuilder&) = delete;
    LogEntryBuilder& operator=(const LogEntryBuilder&) = delete;
    LogEntryBuilder(LogEntryBuilder&& other) noexcept
        : logger_(std::exchange(other.logger_, nullptr))  // Prevent double logging
        , record_(std::move(other.record_))
    {}
    LogEntryBuilder& operator=(LogEntryBuilder&&) = delete;

private:
    Logger<CompileTimeMinLevel>* logger_;
    LogRecord record_;
};

// Dummy builder for compile-time filtered out log levels
class DummyLogEntryBuilder {
public:
    template<typename... Args>
    DummyLogEntryBuilder& tag(Args&&...) noexcept { return *this; }
    template<typename... Args>
    DummyLogEntryBuilder& field(Args&&...) noexcept { return *this; }
    template<typename... Args>
    DummyLogEntryBuilder& exception(Args&&...) noexcept { return *this; }
    DummyLogEntryBuilder& json() noexcept { return *this; }
    DummyLogEntryBuilder& sample(double, LogLevel = LogLevel::TRACE) noexcept { return *this; }
    DummyLogEntryBuilder& every_nth(uint32_t, LogLevel = LogLevel::TRACE) noexcept { return *this; }
};

// Main Logger class with async processing and compile-time level filtering
template<LogLevel CompileTimeMinLevel = LogLevel::INFO>
class Logger {
public:
    using ScopedTagsType = ScopedTags<CompileTimeMinLevel>;
    using ProfileTimerType = ProfileTimer<CompileTimeMinLevel>;
    
    explicit Logger(std::string name) 
        : name_(std::move(name))
        , runtime_min_level_(CompileTimeMinLevel)
        , pattern_("[{timestamp}] {color}{level}{color_reset} [{logger}] {message}{tags}") // Default pattern
        , sampling_counter_(0)
        , rng_(std::random_device{}())
    {
        // Start background worker thread
        worker_thread_ = std::thread([this] { process_log_queue(); });
        worker_id_ = worker_thread_.get_id();
        add_default_sink();
    }
    
    ~Logger() {
        shutdown();
    }
    
    // Neither copyable nor movable: the worker thread points to this object
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // Configuration methods
    
    // It cannot go below CompileTimeMinLevel: those messages are not in the program
    Logger& set_level(LogLevel level) {
        runtime_min_level_.store(level, std::memory_order_relaxed);
        return *this;
    }
    
    bool is_enabled(LogLevel level) const noexcept {
        return level >= CompileTimeMinLevel && level >= runtime_min_level_.load(std::memory_order_relaxed);
    }
    
    // Limits the messages that wait in the queue, and so the memory they use
    Logger& set_queue_limit(std::size_t max_messages, OverflowPolicy policy = OverflowPolicy::BLOCK) {
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            queue_limit_ = std::max<std::size_t>(max_messages, 1);
            overflow_policy_ = policy;
        }
        space_condition_.notify_all();
        return *this;
    }
    
    // Messages lost because the queue was full (OverflowPolicy::DROP) or after shutdown()
    std::size_t dropped_count() const noexcept {
        return dropped_.load(std::memory_order_relaxed);
    }
    
    // Pattern-based formatting
    Logger& set_pattern(const std::string& pattern) {
        std::lock_guard<std::mutex> lock(pattern_mutex_);
        pattern_ = pattern;
        return *this;
    }
    
    // Static tags applied to all messages
    Logger& tag(const std::string& key, const std::string& value) {
        std::lock_guard<std::mutex> lock(static_tags_mutex_);
        static_tags_[key] = value;
        return *this;
    }
    
    Logger& set_global_scope(std::map<std::string, std::string> global_scope) {
        std::lock_guard<std::mutex> lock(static_tags_mutex_);
        global_scope_ = std::move(global_scope);
        return *this;
    }
    
    Logger& add_global_scope_tag(const std::string& key, const std::string& value) {
        std::lock_guard<std::mutex> lock(static_tags_mutex_);
        global_scope_[key] = value;
        return *this;
    }
    
    ScopedTagsType with_scope(std::map<std::string, std::string> tags) {
        return ScopedTagsType(this, std::move(tags));
    }
    
    ProfileTimerType profile(const std::string& operation, LogLevel level = LogLevel::INFO) {
        return ProfileTimerType(this, level, operation);
    }
    
    Logger& add_sink(LogSink sink, FormatType format = FormatType::TEXT) {
        std::lock_guard<std::mutex> lock(sinks_mutex_);
        sinks_.emplace_back(std::move(sink), format);
        return *this;
    }
    
    Logger& set_sampling(SamplingConfig config) {
        std::lock_guard<std::mutex> lock(sampling_mutex_);
        global_sampling_ = config;
        return *this;
    }
    
    // TODO: Add content-based filtering
    // TODO: Add adaptive sampling based on load
    
    // Internal method called by LogEntryBuilder destructor
    void enqueue_log_record(LogRecord record) {
        // Check sampling first
        if (!should_sample(record)) {
            return;
        }
        
        // Add all types of tags to the record in correct priority order
        // Priority: per-message  > scoped > static > global
        std::map<std::string, std::string> final_tags;
        
        {
            std::lock_guard<std::mutex> lock(static_tags_mutex_);
            
            // Start with global scope tags
            for (const auto& [key, value] : global_scope_) {
                final_tags[key] = value;
            }
            
            // Add static tags
            for (const auto& [key, value] : static_tags_) {
                final_tags[key] = value;
            }
        }
        
        // Add the scoped tags of this thread (overwrite static/global if same key)
        ScopedTagsType::apply(this, final_tags);
        
        // Finally, add per-message tags
        for (const auto& [key, value] : record.tags) {
            final_tags[key] = value;
        }
        
        // Update record with final tag hierarchy
        record.tags = std::move(final_tags);
        
        // Enqueue for async processing
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            // A sink that logs runs in the worker thread, which must never wait for itself
            if (log_queue_.size() >= queue_limit_ && std::this_thread::get_id() != worker_id_) {
                if (overflow_policy_ == OverflowPolicy::DROP) {
                    dropped_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                space_condition_.wait(lock, [this] {
                    return shutdown_requested_ || log_queue_.size() < queue_limit_;
                });
            }
            if (shutdown_requested_) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            log_queue_.push(std::move(record));
            ++enqueued_;
        }
        queue_condition_.notify_one();
    }
    
    // Logging methods with compile-time level filtering
    template<typename... Args>
    auto trace(std::format_string<Args...> fmt, Args&&... args) {
        if constexpr (static_cast<int>(LogLevel::TRACE) < static_cast<int>(CompileTimeMinLevel)) {
            return DummyLogEntryBuilder{};
        } else {
            return create_log_entry(LogLevel::TRACE, fmt, std::forward<Args>(args)...);
        }
    }
    
    template<typename... Args>
    auto debug(std::format_string<Args...> fmt, Args&&... args) {
        if constexpr (static_cast<int>(LogLevel::DEBUG) < static_cast<int>(CompileTimeMinLevel)) {
            return DummyLogEntryBuilder{};
        } else {
            return create_log_entry(LogLevel::DEBUG, fmt, std::forward<Args>(args)...);
        }
    }
    
    template<typename... Args>
    auto info(std::format_string<Args...> fmt, Args&&... args) {
        if constexpr (static_cast<int>(LogLevel::INFO) < static_cast<int>(CompileTimeMinLevel)) {
            return DummyLogEntryBuilder{};
        } else {
            return create_log_entry(LogLevel::INFO, fmt, std::forward<Args>(args)...);
        }
    }
    
    template<typename... Args>
    auto warn(std::format_string<Args...> fmt, Args&&... args) {
        if constexpr (static_cast<int>(LogLevel::WARN) < static_cast<int>(CompileTimeMinLevel)) {
            return DummyLogEntryBuilder{};
        } else {
            return create_log_entry(LogLevel::WARN, fmt, std::forward<Args>(args)...);
        }
    }
    
    template<typename... Args>
    auto error(std::format_string<Args...> fmt, Args&&... args) {
        if constexpr (static_cast<int>(LogLevel::ERROR) < static_cast<int>(CompileTimeMinLevel)) {
            return DummyLogEntryBuilder{};
        } else {
            return create_log_entry(LogLevel::ERROR, fmt, std::forward<Args>(args)...);
        }
    }
    
    template<typename... Args>
    auto fatal(std::format_string<Args...> fmt, Args&&... args) {
        if constexpr (static_cast<int>(LogLevel::FATAL) < static_cast<int>(CompileTimeMinLevel)) {
            return DummyLogEntryBuilder{};
        } else {
            return create_log_entry(LogLevel::FATAL, fmt, std::forward<Args>(args)...);
        }
    }
    
    // Waits until all the messages logged so far are in the sinks
    void flush() {
        // The worker thread cannot wait for itself
        if (std::this_thread::get_id() == worker_id_) return;
        std::unique_lock<std::mutex> lock(queue_mutex_);
        const auto target = enqueued_;
        processed_condition_.wait(lock, [this, target] { return processed_ >= target; });
    }
    
    // Manual shutdown (called automatically by destructor)
    void shutdown() {
        {
            // With the lock, the worker cannot miss the notification
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (shutdown_requested_) return;
            shutdown_requested_ = true;
        }
        queue_condition_.notify_all();
        space_condition_.notify_all();
        if (worker_thread_.joinable()) {
            worker_thread_.join();
        }
    }

private:
    std::string name_;
    std::atomic<LogLevel> runtime_min_level_;
    
    // Pattern formatting
    std::string pattern_;
    mutable std::mutex pattern_mutex_;
    
    // Global scope tags (applied to all messages)
    std::map<std::string, std::string> global_scope_;
    
    // Static tags applied to all log records
    std::map<std::string, std::string> static_tags_;
    mutable std::mutex static_tags_mutex_;
    
    // Output sinks with format specifications
    std::vector<FormattedSink> sinks_;
    mutable std::mutex sinks_mutex_;
    
    // Sampling state
    SamplingConfig global_sampling_;
    std::atomic<uint32_t> sampling_counter_;
    mutable std::mt19937 rng_;
    mutable std::mutex sampling_mutex_;
    
    // Async processing queue
    // TODO: Replace with lock-free queue for better performance
    static constexpr std::size_t DEFAULT_QUEUE_LIMIT = 65536;
    
    std::queue<LogRecord> log_queue_;
    std::size_t queue_limit_ = DEFAULT_QUEUE_LIMIT;
    OverflowPolicy overflow_policy_ = OverflowPolicy::BLOCK;
    uint64_t enqueued_ = 0;
    uint64_t processed_ = 0;
    bool shutdown_requested_ = false;
    mutable std::mutex queue_mutex_;  // Protects all the members above
    std::condition_variable queue_condition_;      // New message or shutdown
    std::condition_variable space_condition_;      // Free place in the queue
    std::condition_variable processed_condition_;  // Message written
    std::atomic<std::size_t> dropped_{0};
    std::thread worker_thread_;
    std::thread::id worker_id_;  // It stays valid after join()
    
    template<typename... Args>
    LogEntryBuilder<CompileTimeMinLevel> create_log_entry(LogLevel level, std::format_string<Args...> fmt, Args&&... args) {
        // Check runtime level filter
        if (!is_enabled(level)) {
            return LogEntryBuilder<CompileTimeMinLevel>{nullptr, level, std::string()};
        }
        
        // Format message
        std::string formatted_message;
        try {
            formatted_message = std::format(fmt, std::forward<Args>(args)...);
        } catch (const std::exception&) {
            // The compiler checks the format, but the formatter of a custom type can still fail
            formatted_message = std::string(fmt.get());
        }
        
        return LogEntryBuilder<CompileTimeMinLevel>{this, level, std::move(formatted_message)};
    }
    
    bool should_sample(const LogRecord& record) {
        // Check per-message sampling first
        SamplingConfig sampling = record.sampling;
        std::lock_guard<std::mutex> lock(sampling_mutex_);
        if (sampling.type == SamplingType::NONE) {
            sampling = global_sampling_;
        }
        
        if (sampling.type == SamplingType::NONE) {
            return true;
        }
        
        // Only apply sampling to specified level and above
        if (static_cast<int>(record.level) < static_cast<int>(sampling.min_level)) {
            return true;
        }
        
        switch (sampling.type) {
            case SamplingType::RANDOM: {
                std::uniform_real_distribution<double> dist(0.0, 1.0);
                return dist(rng_) < sampling.rate;
            }
            case SamplingType::EVERY_NTH: {
                uint32_t counter = sampling_counter_.fetch_add(1, std::memory_order_relaxed);
                return (counter % sampling.every_nth) == 0;
            }
            default:
                return true;
        }
    }
    
    void process_log_queue() {
        // TODO: Add batch processing for better performance
        while (true) {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            
            // Wait for records or shutdown
            queue_condition_.wait(lock, [this] {
                return shutdown_requested_ || !log_queue_.empty();
            });
            
            // Process all available records
            while (!log_queue_.empty()) {
                LogRecord record = std::move(log_queue_.front());
                log_queue_.pop();
                // Wake up the callers that wait for a place only when the queue is half empty:
                // one place at a time, the threads would stop and start again at each message
                const bool has_space = log_queue_.size() == queue_limit_ / 2;
                lock.unlock();
                if (has_space) space_condition_.notify_all();
                
                // Format and output the record to all sinks
                output_to_sinks(record);
                
                lock.lock();
                ++processed_;
                processed_condition_.notify_all();
            }
            
            // Exit if shutdown was requested and queue is empty
            if (shutdown_requested_) {
                break;
            }
        }
    }
    
    void output_to_sinks(const LogRecord& record) {
        std::lock_guard<std::mutex> lock(sinks_mutex_);
        for (const auto& formatted_sink : sinks_) {
            try {
                std::string formatted = format_record_for_sink(record, formatted_sink.format_type);
                formatted_sink.sink_fn(formatted);
            } catch (...) {
                // Silently ignore sink errors to prevent logging failures
                // from crashing the application
            }
        }
    }
    
    std::string format_record_for_sink(const LogRecord& record, FormatType format_type) {
        // Per-message JSON override takes precedence
        if (record.use_json) {
            return format_json(record);
        }
        
        switch (format_type) {
            case FormatType::JSON:
                return format_json(record);
            case FormatType::CSV:
                return format_csv(record);
            case FormatType::TEXT:
            default:
                return format_text(record);
        }
    }
    
    // Pattern-based text formatting
    std::string format_text(const LogRecord& record) {
        std::lock_guard<std::mutex> lock(pattern_mutex_);
        return apply_pattern(record, pattern_);
    }
    
    std::string apply_pattern(const LogRecord& record, const std::string& pattern) {
        const auto& metadata = get_level_metadata(record.level);
        
        // Format timestamp
        auto time_t_val = std::chrono::system_clock::to_time_t(record.timestamp);
        std::tm tm_val{};
        localtime_r(&time_t_val, &tm_val);
        
        char timestamp_buffer[32] = {0};
        std::strftime(timestamp_buffer, sizeof(timestamp_buffer), "%Y-%m-%d %H:%M:%S", &tm_val);
        
        std::string fields_tags;
        for (const auto& [key, value] : record.fields) {
            fields_tags += fields_tags.empty() ? " {" : ", ";
            fields_tags += escape_text(key) + "=" + escape_text(field_value_to_string(value));
        }
        for (const auto& [key, value] : record.tags) {
            fields_tags += fields_tags.empty() ? " {" : ", ";
            fields_tags += escape_text(key) + "=" + escape_text(value);
        }
        if (!fields_tags.empty()) fields_tags += "}";
        
        const std::array<std::pair<std::string_view, std::string>, 7> placeholders{{
            {"{timestamp}", timestamp_buffer},
            {"{level}", std::string(metadata.name)},
            {"{color}", std::string(metadata.color_code)},
            {"{color_reset}", std::string(color_reset())},
            {"{logger}", escape_text(name_)},
            {"{message}", escape_text(record.get_message_string())},
            {"{tags}", std::move(fields_tags)},
        }};
        
        // Read the pattern once, from left to right: a placeholder inside a message is only text
        std::string result;
        std::string_view rest = pattern;
        while (!rest.empty()) {
            const auto plain = std::min(rest.find('{'), rest.size());
            result += rest.substr(0, plain);
            rest.remove_prefix(plain);
            if (rest.empty()) break;
            
            const auto found = std::ranges::find_if(placeholders, [&](const auto& placeholder) {
                return rest.starts_with(placeholder.first);
            });
            if (found != placeholders.end()) {
                result += found->second;
                rest.remove_prefix(found->first.size());
            } else {
                result += rest.front();
                rest.remove_prefix(1);
            }
        }
        return result;
    }
    
    std::string format_json(const LogRecord& record) {
        const auto& metadata = get_level_metadata(record.level);
        
        // Format timestamp in ISO 8601
        auto time_t_val = std::chrono::system_clock::to_time_t(record.timestamp);
        std::tm tm_val{};
        gmtime_r(&time_t_val, &tm_val);
        
        // Initialize buffer to zero to avoid garbage data
        char timestamp_buffer[32] = {0};
        std::strftime(timestamp_buffer, sizeof(timestamp_buffer), "%Y-%m-%dT%H:%M:%SZ", &tm_val);
        std::string timestamp_str(timestamp_buffer);
        
        std::string result = std::format(R"({{"timestamp":"{}","level":"{}","logger":"{}","message":"{}",)",
            timestamp_str,
            metadata.name,
            escape_json_string(name_),
            escape_json_string(record.get_message_string()));
        
        // Add fields (typed)
        result += R"("fields":{)";
        bool first_field = true;
        for (const auto& [key, value] : record.fields) {
            if (!first_field) result += ",";
            result += std::format(R"("{}":{})", 
                escape_json_string(key), 
                field_value_to_json(value));
            first_field = false;
        }
        result += "},";
        
        // Add tags (always strings)
        result += R"("tags":{)";
        bool first_tag = true;
        for (const auto& [key, value] : record.tags) {
            if (!first_tag) result += ",";
            result += std::format(R"("{}":"{}")", 
                escape_json_string(key), 
                escape_json_string(value));
            first_tag = false;
        }
        
        result += "}}";
        return result;
    }
    
    std::string format_csv(const LogRecord& record) {
        const auto& metadata = get_level_metadata(record.level);
        
        // Format timestamp
        auto time_t_val = std::chrono::system_clock::to_time_t(record.timestamp);
        std::tm tm_val{};
        localtime_r(&time_t_val, &tm_val);
        
        char timestamp_buffer[32] = {0};
        std::strftime(timestamp_buffer, sizeof(timestamp_buffer), "%Y-%m-%d %H:%M:%S", &tm_val);
        
        // Quotes only when the name needs them
        const std::string csv_name = name_.find_first_of(",\"\r\n") == std::string::npos
            ? name_
            : "\"" + escape_csv_string(name_) + "\"";
        
        // CSV format: timestamp,level,logger,message,fields_and_tags
        std::string result = std::format("{},{},{},\"{}\",\"",
            timestamp_buffer,
            metadata.name,
            csv_name,
            escape_csv_string(record.get_message_string()));
        
        // Add fields and tags as combined CSV field
        bool first = true;
        for (const auto& [key, value] : record.fields) {
            if (!first) result += ",";
            result += escape_csv_string(key + "=" + field_value_to_string(value));
            first = false;
        }
        for (const auto& [key, value] : record.tags) {
            if (!first) result += ",";
            result += escape_csv_string(key + "=" + value);
            first = false;
        }
        result += "\"";
        
        return result;
    }
    
    void add_default_sink() {
        add_sink([](const std::string& record) {
            std::clog << record << '\n';
        }, FormatType::TEXT);
    }
};

} // namespace util
