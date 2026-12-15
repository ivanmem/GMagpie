#pragma once
#include <cstdint>

namespace GMagpie {

// Оценка памяти под апскейл страницы. Калибрована по живым замерам:
// 0,92 МП (1280x720): VSR 1,86 ГБ, VSR+Deblur 2,67 ГБ;
// 8,05 МП (2880x2794): VSR 11,45 ГБ, VSR+Deblur 14,72 ГБ.
// Константы в одном месте: при систематическом расхождении с логом
// «нужно X, свободно Y» их пересматривают по этим строкам.
inline constexpr double UPSCALE_BASE_GB = 0.7;
inline constexpr double UPSCALE_PER_MEGAPIXEL_GB = 1.4;
inline constexpr double DEBLUR_BASE_GB = 0.4;
inline constexpr double DEBLUR_PER_MEGAPIXEL_GB = 0.35;
inline constexpr uint64_t GIB = 1024ull * 1024ull * 1024ull;

// Сколько байт видеопамяти нужно под страницу (с Deblur-стадией или без).
// Нулевой размер - ничего не нужно.
inline uint64_t EstimatePhotoUpscaleBytes(uint32_t width, uint32_t height,
	bool withDeblur) noexcept {
	if (width == 0 || height == 0) return 0;
	const double megapixels = static_cast<double>(width) * height / 1e6;
	double gigabytes = UPSCALE_BASE_GB + UPSCALE_PER_MEGAPIXEL_GB * megapixels;
	if (withDeblur) {
		gigabytes += DEBLUR_BASE_GB + DEBLUR_PER_MEGAPIXEL_GB * megapixels;
	}
	const double bytes = gigabytes * static_cast<double>(GIB);
	return bytes >= static_cast<double>(UINT64_MAX) ? UINT64_MAX
		: static_cast<uint64_t>(bytes);
}

// Что делать со страницей: не апскейлить, только VSR или VSR + Deblur.
enum class PhotoUpscaleDecision { None, VsrOnly, VsrDeblur };

// availableBytes - свободная видеопамять (UINT64_MAX - неизвестно, не мешаем),
// softwareAdapter - WARP/программный адаптер (нативные эффекты там не работают),
// modelCached - основная VSR-модель уже в кэше (дополнительной памяти не просит).
// Правило экрана - как в CalcPhotoEffectStages: фото не меньше кадра хотя бы по
// одной стороне не увеличивается вовсе (Deblur тоже не нужен).
inline PhotoUpscaleDecision DecidePhotoUpscale(uint32_t width, uint32_t height,
	uint32_t screenWidth, uint32_t screenHeight, uint64_t availableBytes,
	bool softwareAdapter, bool modelCached) noexcept {
	if (width == 0 || height == 0 || softwareAdapter) {
		return PhotoUpscaleDecision::None;
	}
	if (width >= screenWidth || height >= screenHeight) {
		return PhotoUpscaleDecision::None;
	}
	const uint64_t vsrBytes = modelCached ? 0 : EstimatePhotoUpscaleBytes(width, height, false);
	if (availableBytes < vsrBytes) {
		return PhotoUpscaleDecision::None;
	}
	const uint64_t deblurExtraBytes =
		EstimatePhotoUpscaleBytes(width, height, true) - EstimatePhotoUpscaleBytes(width, height, false);
	if (availableBytes < vsrBytes + deblurExtraBytes) {
		return PhotoUpscaleDecision::VsrOnly;
	}
	return PhotoUpscaleDecision::VsrDeblur;
}

} // namespace GMagpie
