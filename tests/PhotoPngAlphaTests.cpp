// Интеграционный тест прозрачного PNG: декодирование тем же WinRT API, что в
// PhotoFrameSource (Windows.Graphics.Imaging, BitmapAlphaMode::Straight), и общая
// с продакшеном NormalizeDecodedPhotoBgra. Проверяет, что прозрачный фон
// становится чёрным, а не остаётся белым, и что непрозрачная часть не меняется.
// Запускается без окна и устройства: только декодер и CPU.
#include <windows.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "PhotoPixelComposite.h"

// Тест держится на assert(): сборка с NDEBUG сделала бы его пустым
#ifdef NDEBUG
#error "The PNG alpha test relies on assert(): build it without NDEBUG"
#endif

namespace wgi = winrt::Windows::Graphics::Imaging;
namespace wss = winrt::Windows::Storage::Streams;

// IMemoryBufferReference прячет байты за классическим COM-интерфейсом
struct __declspec(uuid("5b0d3235-4dba-4d44-865e-8f1d0e4fd04d")) __declspec(novtable)
	IMemoryBufferByteAccess : ::IUnknown {
	virtual HRESULT __stdcall GetBuffer(uint8_t** buffer, uint32_t* capacity) = 0;
};

// 64x64 RGBA PNG: непрозрачный красный квадрат 20..44, остальное - белый RGB с
// альфой 0. Именно такой файл показывает баг «фон не чёрный».
static constexpr uint8_t PNG_BYTES[] = {
	0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
	0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x40,
	0x08, 0x06, 0x00, 0x00, 0x00, 0xAA, 0x69, 0x71, 0xDE, 0x00, 0x00, 0x00,
	0xA7, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0xED, 0xD0, 0xB1, 0x09, 0xC0,
	0x30, 0x10, 0x04, 0x41, 0xF5, 0xDF, 0xF4, 0x1B, 0xF7, 0x20, 0x33, 0x32,
	0xDA, 0x60, 0xD2, 0x63, 0xB9, 0x35, 0x33, 0xEB, 0x66, 0x3C, 0x40, 0xE3,
	0x01, 0x1A, 0x0F, 0xD0, 0x78, 0x80, 0xC6, 0x03, 0x34, 0x1E, 0xA0, 0xF1,
	0x00, 0x8D, 0x07, 0x68, 0x3C, 0x40, 0xE3, 0x01, 0x1A, 0x0F, 0xD0, 0x78,
	0x80, 0xC6, 0x03, 0x34, 0x1E, 0xA0, 0xF1, 0x00, 0x8D, 0x07, 0x68, 0x3C,
	0x40, 0xE3, 0x01, 0x1A, 0x0F, 0xD0, 0xF6, 0x8F, 0xBE, 0x93, 0x5F, 0xEA,
	0x80, 0x0E, 0xE8, 0x80, 0x0E, 0xE8, 0x80, 0x0E, 0xE8, 0x80, 0x0E, 0xE8,
	0x80, 0x0E, 0xE8, 0x80, 0x0E, 0xE8, 0x80, 0x0E, 0xE8, 0x80, 0x0E, 0xE8,
	0x80, 0x0E, 0xE8, 0x80, 0x0E, 0xE8, 0x80, 0x0E, 0xE8, 0x80, 0x73, 0x0E,
	0xF8, 0x19, 0x1E, 0xA0, 0xF1, 0x00, 0x8D, 0x07, 0x68, 0x3C, 0x40, 0xE3,
	0x01, 0x1A, 0x0F, 0xD0, 0x78, 0x80, 0xC6, 0x03, 0x34, 0x1E, 0xA0, 0xF1,
	0x00, 0x8D, 0x07, 0x68, 0x3C, 0x40, 0xE3, 0x01, 0x1A, 0x0F, 0xD0, 0x78,
	0x80, 0xC6, 0x03, 0x34, 0x1E, 0xA0, 0xF1, 0x00, 0x8D, 0x07, 0x68, 0x0F,
	0xE1, 0x7C, 0x94, 0xE4, 0x23, 0x28, 0x74, 0x16, 0x00, 0x00, 0x00, 0x00,
	0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};

int main() {
	winrt::init_apartment();

	wss::InMemoryRandomAccessStream stream;
	wss::DataWriter writer(stream);
	writer.WriteBytes(winrt::array_view<const uint8_t>(PNG_BYTES));
	writer.StoreAsync().get();
	writer.FlushAsync().get();
	writer.DetachStream();
	stream.Seek(0);

	const auto decoder = wgi::BitmapDecoder::CreateAsync(stream).get();
	// Те же аргументы, что в PhotoFrameSource::DecodeCanvas. AlphaMode::Straight
	// обязателен: Ignore по контракту не сохраняет альфу (наблюдаемо он отдаёт
	// белый RGB с A=0), а композит ниже считает c*a/255 только для straight.
	const auto bitmap = decoder.GetSoftwareBitmapAsync(
		wgi::BitmapPixelFormat::Bgra8, wgi::BitmapAlphaMode::Straight,
		wgi::BitmapTransform(), wgi::ExifOrientationMode::RespectExifOrientation,
		wgi::ColorManagementMode::ColorManageToSRgb).get();
	assert(bitmap.PixelWidth() == 64 && bitmap.PixelHeight() == 64);

	const auto buffer = bitmap.LockBuffer(wgi::BitmapBufferAccessMode::Read);
	const auto plane = buffer.GetPlaneDescription(0);
	assert(plane.Width == 64 && plane.Height == 64 && plane.Stride >= 64 * 4);
	const auto reference = buffer.CreateReference();
	const auto access = reference.as<IMemoryBufferByteAccess>();
	uint8_t* pixels = nullptr;
	uint32_t capacity = 0;
	assert(SUCCEEDED(access->GetBuffer(&pixels, &capacity)));
	assert(pixels && capacity >= static_cast<uint32_t>(plane.Stride * plane.Height));

	// Копия кадра с реальным шагом: нормализуем её, как продакшен - свою копию
	std::vector<uint8_t> frame(static_cast<size_t>(plane.Stride) * plane.Height);
	for (int32_t y = 0; y < plane.Height; ++y) {
		memcpy(frame.data() + static_cast<size_t>(y) * plane.Stride,
			pixels + plane.StartIndex + static_cast<size_t>(y) * plane.Stride,
			static_cast<size_t>(plane.Width) * 4);
	}
	const auto at = [&](int x, int y) {
		return frame.data() + static_cast<size_t>(y) * plane.Stride + static_cast<size_t>(x) * 4;
	};

	// До композита: прозрачный угол - белый RGB с нулевой альфой (источник бага)
	const uint8_t* cornerBefore = at(2, 2);
	const uint8_t beforeB = cornerBefore[0], beforeG = cornerBefore[1];
	const uint8_t beforeR = cornerBefore[2], beforeA = cornerBefore[3];
	assert(beforeB == 255 && beforeG == 255 && beforeR == 255 && beforeA == 0);

	GMagpie::NormalizeDecodedPhotoBgra(frame.data(), 64, 64, plane.Stride);

	// После: прозрачное - чёрное и непрозрачное, красный центр не пострадал
	const uint8_t* corner = at(2, 2);
	assert(corner[0] == 0 && corner[1] == 0 && corner[2] == 0 && corner[3] == 255);
	const uint8_t* center = at(32, 32);
	assert(center[0] == 0 && center[1] == 0 && center[2] == 255 && center[3] == 255);

	printf("PNG alpha integration: transparent corner %u/%u/%u/%u -> %u/%u/%u/%u, "
		"opaque center %u/%u/%u/%u.\n",
		beforeB, beforeG, beforeR, beforeA,
		corner[0], corner[1], corner[2], corner[3],
		center[0], center[1], center[2], center[3]);
	return 0;
}
