#include "litefs/common/status.h"

#include <cerrno>

namespace litefs {

std::string_view errorCodeName(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::kOk:
      return "OK";
    case ErrorCode::kInvalidArgument:
      return "INVALID_ARGUMENT";
    case ErrorCode::kNotFound:
      return "NOT_FOUND";
    case ErrorCode::kAlreadyExists:
      return "ALREADY_EXISTS";
    case ErrorCode::kNotDirectory:
      return "NOT_DIRECTORY";
    case ErrorCode::kIsDirectory:
      return "IS_DIRECTORY";
    case ErrorCode::kNotEmpty:
      return "NOT_EMPTY";
    case ErrorCode::kPermissionDenied:
      return "PERMISSION_DENIED";
    case ErrorCode::kNoSpace:
      return "NO_SPACE";
    case ErrorCode::kIoError:
      return "IO_ERROR";
    case ErrorCode::kCorruption:
      return "CORRUPTION";
    case ErrorCode::kConflict:
      return "CONFLICT";
    case ErrorCode::kNotSupported:
      return "NOT_SUPPORTED";
    case ErrorCode::kBusy:
      return "BUSY";
    case ErrorCode::kNameTooLong:
      return "NAME_TOO_LONG";
    case ErrorCode::kNotSymlink:
      return "NOT_SYMLINK";
    case ErrorCode::kLoop:
      return "LOOP";
    case ErrorCode::kShutdown:
      return "SHUTDOWN";
  }
  return "UNKNOWN";
}

std::string Status::toString() const {
  if (ok()) {
    return "OK";
  }
  std::string text(errorCodeName(code_));
  if (!message_.empty()) {
    text += ": ";
    text += message_;
  }
  return text;
}

int Status::toErrno() const noexcept {
  switch (code_) {
    case ErrorCode::kOk:
      return 0;
    case ErrorCode::kInvalidArgument:
      return -EINVAL;
    case ErrorCode::kNotFound:
      return -ENOENT;
    case ErrorCode::kAlreadyExists:
      return -EEXIST;
    case ErrorCode::kNotDirectory:
      return -ENOTDIR;
    case ErrorCode::kIsDirectory:
      return -EISDIR;
    case ErrorCode::kNotEmpty:
      return -ENOTEMPTY;
    case ErrorCode::kPermissionDenied:
      return -EACCES;
    case ErrorCode::kNoSpace:
      return -ENOSPC;
    case ErrorCode::kIoError:
    case ErrorCode::kCorruption:
      return -EIO;
    case ErrorCode::kConflict:
      return -EAGAIN;
    case ErrorCode::kNotSupported:
      return -ENOSYS;
    case ErrorCode::kBusy:
      return -EBUSY;
    case ErrorCode::kNameTooLong:
      return -ENAMETOOLONG;
    case ErrorCode::kNotSymlink:
      return -EINVAL;
    case ErrorCode::kLoop:
      return -ELOOP;
    case ErrorCode::kShutdown:
      return -ESHUTDOWN;
  }
  return -EIO;
}

}  // namespace litefs
