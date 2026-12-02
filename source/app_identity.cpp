#include <windows.h>
#include "core.hpp"

int compareAppPath(std::wstring_view left, std::wstring_view right) noexcept {
    if (left == right) return 0;
    if (left.empty()) return -1;
    if (right.empty()) return 1;
    const int order = CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
        right.data(), static_cast<int>(right.size()), TRUE);
    return order ? order - CSTR_EQUAL : left.compare(right);
}
