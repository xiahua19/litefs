// Error handling primitives used across litefs.
//
// `Status` is a small, allocation-light error value; `Result<T>` pairs a value
// with a status.  Both are [[nodiscard]] so that failures cannot be ignored by
// accident.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace litefs {

enum class ErrorCode : int {
  kOk = 0,
  kInvalidArgument,
  kNotFound,
  kAlreadyExists,
  kNotDirectory,
  kIsDirectory,
  kNotEmpty,
  kPermissionDenied,
  kNoSpace,
  kIoError,
  kCorruption,
  kConflict,
  kNotSupported,
  kBusy,
  kNameTooLong,
  kNotSymlink,
  kLoop,
  kShutdown,
};

std::string_view errorCodeName(ErrorCode code) noexcept;

class [[nodiscard]] Status {
 public:
  Status() noexcept = default;
  Status(ErrorCode code, std::string message) : code_(code), message_(std::move(message)) {}

  static Status success() noexcept { return {}; }
  static Status invalidArgument(std::string message) {
    return {ErrorCode::kInvalidArgument, std::move(message)};
  }
  static Status notFound(std::string message) { return {ErrorCode::kNotFound, std::move(message)}; }
  static Status alreadyExists(std::string message) {
    return {ErrorCode::kAlreadyExists, std::move(message)};
  }
  static Status notDirectory(std::string message) {
    return {ErrorCode::kNotDirectory, std::move(message)};
  }
  static Status isDirectory(std::string message) {
    return {ErrorCode::kIsDirectory, std::move(message)};
  }
  static Status notEmpty(std::string message) { return {ErrorCode::kNotEmpty, std::move(message)}; }
  static Status ioError(std::string message) { return {ErrorCode::kIoError, std::move(message)}; }
  static Status corruption(std::string message) {
    return {ErrorCode::kCorruption, std::move(message)};
  }
  static Status conflict(std::string message) { return {ErrorCode::kConflict, std::move(message)}; }
  static Status notSupported(std::string message) {
    return {ErrorCode::kNotSupported, std::move(message)};
  }

  [[nodiscard]] bool ok() const noexcept { return code_ == ErrorCode::kOk; }
  [[nodiscard]] ErrorCode code() const noexcept { return code_; }
  [[nodiscard]] const std::string& message() const noexcept { return message_; }
  [[nodiscard]] std::string toString() const;

  // Negative errno suitable for a FUSE reply.
  [[nodiscard]] int toErrno() const noexcept;

 private:
  ErrorCode code_{ErrorCode::kOk};
  std::string message_;
};

template<typename T>
class [[nodiscard]] Result {
 public:
  Result(T value) : value_(std::move(value)) {}         // NOLINT(google-explicit-constructor)
  Result(Status status) : status_(std::move(status)) {  // NOLINT(google-explicit-constructor)
    if (status_.ok()) {
      status_ = Status::invalidArgument("Result constructed from an OK status without a value");
    }
  }

  [[nodiscard]] bool ok() const noexcept { return status_.ok(); }
  [[nodiscard]] const Status& status() const noexcept { return status_; }

  [[nodiscard]] T& value() & { return *value_; }
  [[nodiscard]] const T& value() const& { return *value_; }
  [[nodiscard]] T&& value() && { return std::move(*value_); }

  [[nodiscard]] T& operator*() & { return *value_; }
  [[nodiscard]] const T& operator*() const& { return *value_; }
  [[nodiscard]] T* operator->() { return &*value_; }
  [[nodiscard]] const T* operator->() const { return &*value_; }

 private:
  Status status_;
  std::optional<T> value_;
};

}  // namespace litefs

#define LITEFS_CONCAT_INNER(a, b) a##b
#define LITEFS_CONCAT(a, b) LITEFS_CONCAT_INNER(a, b)

// Evaluates `expr`; returns its status if it is not OK.
#define LITEFS_RETURN_IF_ERROR(expr)                                   \
  do {                                                                 \
    ::litefs::Status LITEFS_CONCAT(litefs_status_, __LINE__) = (expr); \
    if (!LITEFS_CONCAT(litefs_status_, __LINE__).ok()) {               \
      return LITEFS_CONCAT(litefs_status_, __LINE__);                  \
    }                                                                  \
  } while (false)

// Evaluates `expr`; on failure returns its status, otherwise binds the value
// to `decl`.  `decl` may be `auto x` or an existing variable name.
#define LITEFS_ASSIGN_OR_RETURN(decl, expr)                  \
  auto LITEFS_CONCAT(litefs_result_, __LINE__) = (expr);     \
  if (!LITEFS_CONCAT(litefs_result_, __LINE__).ok()) {       \
    return LITEFS_CONCAT(litefs_result_, __LINE__).status(); \
  }                                                          \
  decl = std::move(LITEFS_CONCAT(litefs_result_, __LINE__)).value()
