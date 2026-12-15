#pragma once
#include <cstddef>
#include <cstdint>

namespace GMagpie {

// Фотография показывается непрозрачно, а цепь и представление считают кадр
// BGRA8 straight с альфой 255. Прозрачные пиксели PNG/WebP при этом не должны
// протаскивать свой RGB на экран: компонуем straight-альфу над чёрным фоном.
// Обрабатываются только целые BGRA-пиксели; хвост byteCount % 4 не читается.
inline void CompositeBgraOverBlack(uint8_t* pixels, size_t byteCount) noexcept {
	if (!pixels) return;
	const size_t count = byteCount / 4;
	for (size_t i = 0; i < count; ++i) {
		uint8_t* p = pixels + i * 4;
		const uint32_t alpha = p[3];
		if (alpha == 255) continue;
		p[0] = static_cast<uint8_t>((p[0] * alpha + 127) / 255);
		p[1] = static_cast<uint8_t>((p[1] * alpha + 127) / 255);
		p[2] = static_cast<uint8_t>((p[2] * alpha + 127) / 255);
		p[3] = 255;
	}
}

// Построчный проход по декодированному кадру: между строками может быть
// выравнивающий зазор (stride > width * 4), его не трогаем. Невалидные входы -
// ранний выход без чтения памяти.
inline void NormalizeDecodedPhotoBgra(uint8_t* pixels, uint32_t width, uint32_t height,
	uint32_t stride) noexcept {
	if (!pixels || width == 0 || height == 0 ||
		static_cast<size_t>(stride) < static_cast<size_t>(width) * 4) {
		return;
	}
	for (uint32_t y = 0; y < height; ++y) {
		CompositeBgraOverBlack(pixels + static_cast<size_t>(y) * stride,
			static_cast<size_t>(width) * 4);
	}
}

} // namespace GMagpie
