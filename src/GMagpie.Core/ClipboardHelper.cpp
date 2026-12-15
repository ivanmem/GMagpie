#include "pch.h"
#include "ClipboardHelper.h"
#include "ClipboardImage.h"
#include "include/TextureExportPixels.h"
#include "Logger.h"
#include <wincodec.h>
#include <objbase.h>
#include <cstring>
#include <fstream>
#include <limits>
#include <vector>
#include <span>

namespace GMagpie {

static HGLOBAL BuildDibHGlobal(
	uint32_t width,
	uint32_t height,
	const std::vector<uint8_t>& rgbaPixels
) noexcept {
	const size_t rowBytes = static_cast<size_t>(width) * 4;
	const size_t imageBytes = rowBytes * height;
	const size_t dibBytes = sizeof(BITMAPINFOHEADER) + imageBytes;

	HGLOBAL hDib = GlobalAlloc(GMEM_MOVEABLE, dibBytes);
	if (!hDib) {
		Logger::Get().Win32Error("ClipboardHelper: GlobalAlloc for CF_DIB failed");
		return nullptr;
	}
	auto freeDib = wil::scope_exit([&] {
		if (hDib) {
			GlobalFree(hDib);
		}
	});

	auto* dibPtr = static_cast<uint8_t*>(GlobalLock(hDib));
	if (!dibPtr) {
		Logger::Get().Win32Error("ClipboardHelper: GlobalLock for CF_DIB failed");
		return nullptr;
	}

	BITMAPINFOHEADER bih{};
	bih.biSize = sizeof(BITMAPINFOHEADER);
	bih.biWidth = static_cast<LONG>(width);
	bih.biHeight = static_cast<LONG>(height); // positive height: bottom-up DIB
	bih.biPlanes = 1;
	bih.biBitCount = 32;
	bih.biCompression = BI_RGB;
	bih.biSizeImage = static_cast<DWORD>(imageBytes);
	std::memcpy(dibPtr, &bih, sizeof(bih));

	uint8_t* dstPixels = dibPtr + sizeof(bih);
	for (uint32_t y = 0; y < height; ++y) {
		const uint8_t* srcRow = rgbaPixels.data() + static_cast<size_t>(y) * rowBytes;
		uint8_t* dstRow = dstPixels + static_cast<size_t>(height - 1 - y) * rowBytes;
		for (uint32_t x = 0; x < width; ++x) {
			const size_t offset = static_cast<size_t>(x) * 4;
			dstRow[offset + 0] = srcRow[offset + 2]; // B
			dstRow[offset + 1] = srcRow[offset + 1]; // G
			dstRow[offset + 2] = srcRow[offset + 0]; // R
			dstRow[offset + 3] = 255;
		}
	}

	GlobalUnlock(hDib);

	HGLOBAL result = hDib;
	hDib = nullptr;
	return result;
}

static HGLOBAL EncodeImageHGlobal(
	uint32_t width,
	uint32_t height,
	const std::vector<uint8_t>& bgraPixels,
	const GUID& containerFormat,
	const char* formatLabel,
	bool jpegQuality
) noexcept {
	try {
		const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		const bool shouldUninit = (comHr == S_OK || comHr == S_FALSE);
		if (FAILED(comHr) && comHr != RPC_E_CHANGED_MODE) {
			Logger::Get().ComWarn("ClipboardHelper: CoInitializeEx failed", comHr);
			return nullptr;
		}
		// Destroy all COM objects before CoUninitialize runs.
		const auto comCleanup = wil::scope_exit([shouldUninit] {
			if (shouldUninit) {
				CoUninitialize();
			}
		});

		winrt::com_ptr<IWICImagingFactory2> wicFactory;
		HRESULT hr = CoCreateInstance(
			CLSID_WICImagingFactory,
			nullptr,
			CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(wicFactory.put())
		);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: Create IWICImagingFactory2 failed", hr);
			return nullptr;
		}

		winrt::com_ptr<IStream> stream;
		hr = CreateStreamOnHGlobal(nullptr, TRUE, stream.put());
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: CreateStreamOnHGlobal failed", hr);
			return nullptr;
		}

		winrt::com_ptr<IWICBitmapEncoder> encoder;
		hr = wicFactory->CreateEncoder(containerFormat, nullptr, encoder.put());
		if (FAILED(hr)) {
			Logger::Get().ComWarn(fmt::format("ClipboardHelper: CreateEncoder({}) failed", formatLabel), hr);
			return nullptr;
		}

		hr = encoder->Initialize(stream.get(), WICBitmapEncoderNoCache);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapEncoder::Initialize failed", hr);
			return nullptr;
		}

		winrt::com_ptr<IWICBitmapFrameEncode> frameEncoder;
		if (jpegQuality) {
			// JPEG в буфере — регистрируемый формат рядом с DIB+PNG: качество 90.
			// Отказ свойства не критичен — энкодер возьмёт значение по умолчанию.
			winrt::com_ptr<IPropertyBag2> properties;
			hr = encoder->CreateNewFrame(frameEncoder.put(), properties.put());
			if (SUCCEEDED(hr) && properties) {
				VARIANT value;
				VariantInit(&value);
				value.vt = VT_UI1;
				value.bVal = 90;
				PROPBAG2 property{};
				property.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
				property.dwType = VT_UI1;
				properties->Write(1, &property, &value);
				VariantClear(&value);
			}
		} else {
			hr = encoder->CreateNewFrame(frameEncoder.put(), nullptr);
		}
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: CreateNewFrame failed", hr);
			return nullptr;
		}

		hr = frameEncoder->Initialize(nullptr);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::Initialize failed", hr);
			return nullptr;
		}

		hr = frameEncoder->SetSize(width, height);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::SetSize failed", hr);
			return nullptr;
		}

		const WICPixelFormatGUID srcFormat = GUID_WICPixelFormat32bppBGRA;
		WICPixelFormatGUID destFormat = srcFormat;
		hr = frameEncoder->SetPixelFormat(&destFormat);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::SetPixelFormat failed", hr);
			return nullptr;
		}

		const UINT stride = width * 4;
		const UINT bufferSize = static_cast<UINT>(bgraPixels.size());
		if (destFormat == srcFormat) {
			hr = frameEncoder->WritePixels(height, stride, bufferSize, const_cast<BYTE*>(bgraPixels.data()));
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::WritePixels failed", hr);
				return nullptr;
			}
		} else {
			winrt::com_ptr<IWICBitmap> memBmp;
			hr = wicFactory->CreateBitmapFromMemory(
				width,
				height,
				srcFormat,
				stride,
				bufferSize,
				const_cast<BYTE*>(bgraPixels.data()),
				memBmp.put()
			);
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: CreateBitmapFromMemory failed", hr);
				return nullptr;
			}

			winrt::com_ptr<IWICFormatConverter> converter;
			hr = wicFactory->CreateFormatConverter(converter.put());
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: CreateFormatConverter failed", hr);
				return nullptr;
			}

			hr = converter->Initialize(
				memBmp.get(),
				destFormat,
				WICBitmapDitherTypeNone,
				nullptr,
				0.0,
				WICBitmapPaletteTypeMedianCut
			);
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: IWICFormatConverter::Initialize failed", hr);
				return nullptr;
			}

			hr = frameEncoder->WriteSource(converter.get(), nullptr);
			if (FAILED(hr)) {
				Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::WriteSource failed", hr);
				return nullptr;
			}
		}

		hr = frameEncoder->Commit();
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapFrameEncode::Commit failed", hr);
			return nullptr;
		}

		hr = encoder->Commit();
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IWICBitmapEncoder::Commit failed", hr);
			return nullptr;
		}

		STATSTG stat{};
		hr = stream->Stat(&stat, STATFLAG_NONAME);
		if (FAILED(hr) || stat.cbSize.QuadPart == 0 ||
			stat.cbSize.QuadPart > std::numeric_limits<ULONG>::max()) {
			Logger::Get().ComWarn("ClipboardHelper: IStream::Stat failed or invalid PNG size", hr);
			return nullptr;
		}

		const ULONG pngSize = static_cast<ULONG>(stat.cbSize.QuadPart);
		LARGE_INTEGER seekOrigin{};
		hr = stream->Seek(seekOrigin, STREAM_SEEK_SET, nullptr);
		if (FAILED(hr)) {
			Logger::Get().ComWarn("ClipboardHelper: IStream::Seek failed", hr);
			return nullptr;
		}

		HGLOBAL hPng = GlobalAlloc(GMEM_MOVEABLE, pngSize);
		if (!hPng) {
			Logger::Get().Win32Warn("ClipboardHelper: GlobalAlloc for PNG failed");
			return nullptr;
		}
		auto freePng = wil::scope_exit([&] {
			if (hPng) {
				GlobalFree(hPng);
			}
		});

		auto* pngPtr = static_cast<uint8_t*>(GlobalLock(hPng));
		if (!pngPtr) {
			Logger::Get().Win32Warn("ClipboardHelper: GlobalLock for PNG failed");
			return nullptr;
		}

		ULONG totalRead = 0;
		while (totalRead < pngSize) {
			ULONG chunkRead = 0;
			hr = stream->Read(pngPtr + totalRead, pngSize - totalRead, &chunkRead);
			if (FAILED(hr) || chunkRead == 0) {
				GlobalUnlock(hPng);
				Logger::Get().ComWarn("ClipboardHelper: IStream::Read failed", hr);
				return nullptr;
			}
			totalRead += chunkRead;
		}
		GlobalUnlock(hPng);

		HGLOBAL result = hPng;
		hPng = nullptr;
		return result;
	} catch (...) {
		Logger::Get().Warn("ClipboardHelper: Unexpected exception while encoding clipboard PNG");
		return nullptr;
	}
}

bool ClipboardHelper::CopyProcessedImageToClipboard(
	uint32_t width,
	uint32_t height,
	DXGI_FORMAT format,
	std::span<const uint8_t> pixels,
	uint32_t rowPitch,
	const ColorDescription* hdrColor
) noexcept {
	try {
		if (width == 0 || height == 0 ||
			width > static_cast<uint32_t>(std::numeric_limits<LONG>::max()) ||
			height > static_cast<uint32_t>(std::numeric_limits<LONG>::max())) {
			Logger::Get().Error("ClipboardHelper: Invalid image dimensions");
			return false;
		}

		std::vector<uint8_t> rgbaPixels;
		if (!PreparePngPixels(width, height, format, pixels, rowPitch, hdrColor, rgbaPixels)) {
			Logger::Get().Error("ClipboardHelper: PreparePngPixels failed");
			return false;
		}

		// Force opaque alpha so D3D/GDI backbuffers with A=0 paste opaque everywhere.
		for (size_t i = 3; i < rgbaPixels.size(); i += 4) {
			rgbaPixels[i] = 255;
		}

		HGLOBAL hDib = BuildDibHGlobal(width, height, rgbaPixels);
		if (!hDib) {
			return false;
		}
		auto freeDib = wil::scope_exit([&] {
			if (hDib) {
				GlobalFree(hDib);
			}
		});

		const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
		std::vector<uint8_t> bgraPixels(rgbaPixels.size());
		for (size_t i = 0; i < rgbaPixels.size(); i += 4) {
			bgraPixels[i + 0] = rgbaPixels[i + 2]; // B
			bgraPixels[i + 1] = rgbaPixels[i + 1]; // G
			bgraPixels[i + 2] = rgbaPixels[i + 0]; // R
			bgraPixels[i + 3] = 255;
		}
		HGLOBAL hPng = pngFmt ? EncodeImageHGlobal(width, height, bgraPixels, GUID_ContainerFormatPng, "PNG", false) : nullptr;
		auto freePng = wil::scope_exit([&] {
			if (hPng) {
				GlobalFree(hPng);
			}
		});

		// JPEG — регистрируемый формат рядом с DIB+PNG (стандартного JPEG-формата
		// у Windows нет): кто его ищет, возьмёт компактный JPEG, остальные — PNG/DIB.
		// Отказ энкода не валит копирование.
		const UINT jpegFmt = RegisterClipboardFormatW(L"JPEG");
		HGLOBAL hJpeg = jpegFmt ? EncodeImageHGlobal(width, height, bgraPixels, GUID_ContainerFormatJpeg, "JPEG", true) : nullptr;
		auto freeJpeg = wil::scope_exit([&] {
			if (hJpeg) {
				GlobalFree(hJpeg);
			}
		});

		bool opened = false;
		for (int attempt = 0; attempt < 5; ++attempt) {
			if (OpenClipboard(nullptr)) {
				opened = true;
				break;
			}
			Sleep(10);
		}
		if (!opened) {
			Logger::Get().Win32Error("ClipboardHelper: OpenClipboard failed after retries");
			return false;
		}
		const auto closeClipboard = wil::scope_exit([] { CloseClipboard(); });

		if (!EmptyClipboard()) {
			Logger::Get().Win32Error("ClipboardHelper: EmptyClipboard failed");
			return false;
		}

		bool dibCopied = false;
		if (SetClipboardData(CF_DIB, hDib) != nullptr) {
			hDib = nullptr;
			dibCopied = true;
		} else {
			Logger::Get().Win32Error("ClipboardHelper: SetClipboardData(CF_DIB) failed");
		}

		bool pngCopied = false;
		if (pngFmt != 0 && hPng != nullptr) {
			if (SetClipboardData(pngFmt, hPng) != nullptr) {
				hPng = nullptr;
				pngCopied = true;
			} else {
				Logger::Get().Win32Warn("ClipboardHelper: SetClipboardData(PNG) failed");
			}
		}

		bool jpegCopied = false;
		if (jpegFmt != 0 && hJpeg != nullptr) {
			if (SetClipboardData(jpegFmt, hJpeg) != nullptr) {
				hJpeg = nullptr;
				jpegCopied = true;
			} else {
				Logger::Get().Win32Warn("ClipboardHelper: SetClipboardData(JPEG) failed");
			}
		}

		// Успех — хотя бы один формат встал: PNG/JPEG без DIB тоже вставляются.
		return dibCopied || pngCopied || jpegCopied;
	} catch (...) {
		Logger::Get().Error("ClipboardHelper: Unexpected exception copying image to clipboard");
		return false;
	}
}

// --- Картинка из буфера в файл (Ctrl+V в главном окне) -----------------------

namespace {

UINT PngClipboardFormat() noexcept {
	static const UINT format = RegisterClipboardFormatW(L"PNG");
	return format;
}

// Данные формата PNG могут лежать как IStream, а не HGLOBAL. Проверять указатель
// небезопасно: HGLOBAL, прочитанный как интерфейс, уводит в AV, поэтому попытка
// изолирована SEH в функции без C++-объектов.
bool TryWriteClipboardStream(HANDLE handle, std::ofstream& file) noexcept {
	__try {
		IStream* stream = nullptr;
		if (FAILED(reinterpret_cast<IUnknown*>(handle)->QueryInterface(
				IID_PPV_ARGS(&stream))) || !stream) {
			return false;
		}
		auto* buffer = new (std::nothrow) BYTE[64 * 1024];
		if (!buffer) {
			stream->Release();
			return false;
		}
		bool ok = true;
		for (;;) {
			ULONG read = 0;
			if (FAILED(stream->Read(buffer, 64 * 1024, &read)) || read == 0) {
				break;
			}
			file.write(reinterpret_cast<const char*>(buffer), static_cast<std::streamsize>(read));
			if (!file) {
				ok = false;
				break;
			}
		}
		const bool good = ok && file.good();
		delete[] buffer;
		stream->Release();
		return good;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

bool WriteAllBytes(const std::filesystem::path& path, const void* data, size_t size) noexcept {
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	if (!file) return false;
	file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
	file.flush();
	return file.good();
}

// DIB (заголовок+палитра+биты) в BMP-файл. У 32bpp альфа у буфера часто нулевая —
// картинка считается непрозрачной, байты альфы проставляются в 255.
bool WriteDibAsBmp(const std::filesystem::path& path, std::vector<uint8_t>& dib) noexcept {
	if (dib.size() < sizeof(BITMAPINFOHEADER)) return false;
	auto* bih = reinterpret_cast<BITMAPINFOHEADER*>(dib.data());
	const uint32_t headerSize = bih->biSize;
	if (headerSize < sizeof(BITMAPINFOHEADER) || headerSize > dib.size()) return false;
	const uint32_t colors = bih->biClrUsed != 0 ? bih->biClrUsed
		: (bih->biBitCount <= 8 ? (1u << bih->biBitCount) : 0u);
	const size_t paletteBytes = static_cast<size_t>(colors) * sizeof(RGBQUAD);
	const size_t maskBytes = (bih->biCompression == BI_BITFIELDS && headerSize == sizeof(BITMAPINFOHEADER))
		? 3 * sizeof(DWORD) : 0;
	const size_t bitsOffset = static_cast<size_t>(headerSize) + paletteBytes + maskBytes;
	if (bitsOffset > dib.size()) return false;
	if (bih->biBitCount == 32) {
		for (size_t i = bitsOffset + 3; i < dib.size(); i += 4) {
			dib[i] = 0xFF;
		}
	}
	if (bih->biCompression == BI_RGB) {
		bih->biSizeImage = static_cast<DWORD>(dib.size() - bitsOffset);
	}
	BITMAPFILEHEADER fileHeader{};
	fileHeader.bfType = 0x4D42; // 'BM'
	fileHeader.bfSize = static_cast<DWORD>(sizeof(fileHeader) + dib.size());
	fileHeader.bfOffBits = static_cast<DWORD>(sizeof(fileHeader) + bitsOffset);
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	if (!file) return false;
	file.write(reinterpret_cast<const char*>(&fileHeader), sizeof(fileHeader));
	file.write(reinterpret_cast<const char*>(dib.data()), static_cast<std::streamsize>(dib.size()));
	file.flush();
	return file.good();
}

} // namespace

bool ClipboardHasImage() noexcept {
	return IsClipboardFormatAvailable(CF_BITMAP) || IsClipboardFormatAvailable(CF_DIB) ||
		IsClipboardFormatAvailable(CF_DIBV5) ||
		(PngClipboardFormat() != 0 && IsClipboardFormatAvailable(PngClipboardFormat()));
}

const wchar_t* ClipboardImageExtension() noexcept {
	return (PngClipboardFormat() != 0 && IsClipboardFormatAvailable(PngClipboardFormat()))
		? L".png" : L".bmp";
}

// Расширение под фактический формат: PNG не прочитался, записался DIB — файл
// переименовывается в .bmp, иначе плейлист/WIC получат неверное расширение.
// Неудачное переименование — честный отказ: вызывающий не должен считать
// формат соответствующим расширению.
static bool FinishClipboardFile(std::filesystem::path& path, const wchar_t* actualExt) noexcept {
	if (path.extension() == actualExt) return true;
	std::filesystem::path renamed = path;
	renamed.replace_extension(actualExt);
	std::error_code ec;
	std::filesystem::rename(path, renamed, ec);
	if (ec) {
		std::filesystem::copy_file(path, renamed, std::filesystem::copy_options::overwrite_existing, ec);
		if (ec) return false;
		std::error_code removeEc;
		std::filesystem::remove(path, removeEc);
	}
	path = renamed;
	return true;
}

bool SaveClipboardImageToFile(std::filesystem::path& path) noexcept {
	try {
		bool opened = false;
		for (int attempt = 0; attempt < 5 && !opened; ++attempt) {
			opened = OpenClipboard(nullptr) != FALSE;
			if (!opened) Sleep(10);
		}
		if (!opened) {
			Logger::Get().Win32Warn("ClipboardHelper: OpenClipboard failed for clipboard image");
			return false;
		}
		const auto closeClipboard = wil::scope_exit([] { CloseClipboard(); });

		const UINT pngFormat = PngClipboardFormat();
		if (pngFormat != 0 && IsClipboardFormatAvailable(pngFormat)) {
			if (HANDLE handle = GetClipboardData(pngFormat)) {
				std::ofstream file(path, std::ios::binary | std::ios::trunc);
				if (file && TryWriteClipboardStream(handle, file)) {
					file.flush();
					if (file.good()) return FinishClipboardFile(path, L".png");
				}
				if (void* data = GlobalLock(handle)) {
					const size_t size = GlobalSize(handle);
					const bool ok = size > 0 && WriteAllBytes(path, data, size);
					GlobalUnlock(handle);
					if (ok) return FinishClipboardFile(path, L".png");
				}
			}
		}

		for (UINT format : { CF_DIB, CF_DIBV5 }) {
			if (!IsClipboardFormatAvailable(format)) continue;
			HANDLE handle = GetClipboardData(format);
			if (!handle) continue;
			void* data = GlobalLock(handle);
			if (!data) continue;
			const size_t size = GlobalSize(handle);
			std::vector<uint8_t> dib(static_cast<const uint8_t*>(data),
				static_cast<const uint8_t*>(data) + size);
			GlobalUnlock(handle);
			if (WriteDibAsBmp(path, dib)) return FinishClipboardFile(path, L".bmp");
		}

		if (IsClipboardFormatAvailable(CF_BITMAP)) {
			HBITMAP bitmap = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
			BITMAP bm{};
			if (bitmap && GetObjectW(bitmap, sizeof(bm), &bm) > 0 && bm.bmWidth > 0 && bm.bmHeight != 0) {
				const int height = bm.bmHeight < 0 ? -bm.bmHeight : bm.bmHeight;
				BITMAPINFOHEADER bih{};
				bih.biSize = sizeof(bih);
				bih.biWidth = bm.bmWidth;
				bih.biHeight = height;
				bih.biPlanes = 1;
				bih.biBitCount = 32;
				bih.biCompression = BI_RGB;
				std::vector<uint8_t> dib(sizeof(BITMAPINFOHEADER) +
					static_cast<size_t>(bm.bmWidth) * static_cast<size_t>(height) * 4);
				HDC screenDc = GetDC(nullptr);
				const int lines = screenDc ? GetDIBits(screenDc, bitmap, 0,
					static_cast<UINT>(height), dib.data() + sizeof(BITMAPINFOHEADER),
					reinterpret_cast<BITMAPINFO*>(&bih), DIB_RGB_COLORS) : 0;
				if (screenDc) ReleaseDC(nullptr, screenDc);
				if (lines == height) {
					// Заголовок в буфере — тот, что заполнил GetDIBits
					std::memcpy(dib.data(), &bih, sizeof(bih));
					if (WriteDibAsBmp(path, dib)) return FinishClipboardFile(path, L".bmp");
				}
			}
		}
		return false;
	} catch (...) {
		Logger::Get().Error("ClipboardHelper: Unexpected exception reading clipboard image");
		return false;
	}
}

}
