#pragma once
#include <string>

namespace BA::permission::internal {
inline std::string permissionKey(std::string key) {
    for (char& c : key) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return key;
}
} // namespace BA::permission::internal
