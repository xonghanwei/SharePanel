#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace sc {

using Bytes = std::vector<std::uint8_t>;
using String = std::string;

enum class ErrorCode {
    Ok,
    InvalidHeader,
    InvalidBodyGuard,
    CrcFailed,
    InvalidPayload,
    InvalidArgument,
    Unsupported,
    RateLimited,
    NotConnected,
    Timeout,
    PersistenceFailed,
    PermissionDenied,
    InternalError
};

inline const char* errorName(ErrorCode code) {
    switch (code) {
    case ErrorCode::Ok: return "Ok";
    case ErrorCode::InvalidHeader: return "InvalidHeader";
    case ErrorCode::InvalidBodyGuard: return "InvalidBodyGuard";
    case ErrorCode::CrcFailed: return "CrcFailed";
    case ErrorCode::InvalidPayload: return "InvalidPayload";
    case ErrorCode::InvalidArgument: return "InvalidArgument";
    case ErrorCode::Unsupported: return "Unsupported";
    case ErrorCode::RateLimited: return "RateLimited";
    case ErrorCode::NotConnected: return "NotConnected";
    case ErrorCode::Timeout: return "Timeout";
    case ErrorCode::PersistenceFailed: return "PersistenceFailed";
    case ErrorCode::PermissionDenied: return "PermissionDenied";
    case ErrorCode::InternalError: return "InternalError";
    }
    return "Unknown";
}

template <typename T>
struct Result {
    ErrorCode error = ErrorCode::InternalError;
    T value{};

    bool ok() const { return error == ErrorCode::Ok; }
};

struct VoidResult {
    ErrorCode error = ErrorCode::InternalError;

    bool ok() const { return error == ErrorCode::Ok; }
};

} // namespace sc
