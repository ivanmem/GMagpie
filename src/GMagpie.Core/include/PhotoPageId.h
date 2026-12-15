#pragma once
#include <cstdint>
#include <functional>
#include <string_view>

namespace GMagpie {

// Номер страницы фото по пути файла: один и тот же у источника кадров и у
// быстрого показа оригинала на фронте. Никогда не ноль (| 1) - ноль значит
// «страницы нет».
inline uint64_t PhotoPageIdOf(std::wstring_view path) noexcept {
	return std::hash<std::wstring_view>{}(path) | 1;
}

} // namespace GMagpie
