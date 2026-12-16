#include "pch.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include "GalleryApiServer.h"
#include "App.h"
#include "AppSettings.h"
#include "CommonSharedConstants.h"
#include "GalleryService.h"
#include "Logger.h"
#include "Win32Helper.h"
#include <fstream>
#include <winrt/Windows.Data.Json.h>
#include <wincodec.h>

#pragma comment(lib, "ws2_32.lib")

using namespace ::GMagpie;
using namespace winrt::GMagpie::implementation;

namespace fs = std::filesystem;

namespace GMagpie {

GalleryApiServer& GalleryApiServer::Get() noexcept {
	static GalleryApiServer server;
	return server;
}

namespace {

constexpr size_t MAX_BODY_BYTES = 32ull * 1024 * 1024;
constexpr size_t MAX_HEADER_BYTES = 64 * 1024;
constexpr int MAX_CONNECTIONS = 8;

std::string ToLowerAscii(std::string_view value) {
	std::string result(value);
	for (char& c : result) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return result;
}

std::string TrimAscii(std::string_view value) {
	while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
	while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) value.remove_suffix(1);
	return std::string(value);
}

int Base64Value(char c) noexcept {
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+') return 62;
	if (c == '/') return 63;
	return -1;
}

std::vector<uint8_t> Base64Decode(std::string_view text) {
	std::string clean;
	clean.reserve(text.size());
	for (char c : text) {
		if (c != ' ' && c != '\t' && c != '\r' && c != '\n') clean.push_back(c);
	}
	while (clean.size() % 4 != 0 && !clean.empty() && clean.back() != '=') clean.push_back('=');
	std::vector<uint8_t> result;
	result.reserve(clean.size() / 4 * 3);
	for (size_t i = 0; i + 4 <= clean.size(); i += 4) {
		const int a = Base64Value(clean[i]);
		const int b = Base64Value(clean[i + 1]);
		const int c = clean[i + 2] == '=' ? 0 : Base64Value(clean[i + 2]);
		const int d = clean[i + 3] == '=' ? 0 : Base64Value(clean[i + 3]);
		if (a < 0 || b < 0 || c < 0 || d < 0) return {};
		result.push_back(static_cast<uint8_t>((a << 2) | (b >> 4)));
		if (clean[i + 2] != '=') result.push_back(static_cast<uint8_t>(((b & 0xF) << 4) | (c >> 2)));
		if (clean[i + 3] != '=') result.push_back(static_cast<uint8_t>(((c & 0x3) << 6) | d));
	}
	return result;
}

std::string Base64Encode(const std::vector<uint8_t>& data) {
	static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string result;
	result.reserve((data.size() + 2) / 3 * 4);
	for (size_t i = 0; i < data.size(); i += 3) {
		const size_t remain = data.size() - i;
		const uint32_t chunk = data[i] << 16 |
			(remain > 1 ? static_cast<uint32_t>(data[i + 1]) << 8 : 0) |
			(remain > 2 ? data[i + 2] : 0);
		result.push_back(alphabet[(chunk >> 18) & 63]);
		result.push_back(alphabet[(chunk >> 12) & 63]);
		result.push_back(remain > 1 ? alphabet[(chunk >> 6) & 63] : '=');
		result.push_back(remain > 2 ? alphabet[chunk & 63] : '=');
	}
	return result;
}

// Расширение по MIME data URL, иначе по магическим байтам; nullptr — не картинка.
const wchar_t* ImageExtensionFor(const std::string& mime, const std::vector<uint8_t>& bytes) noexcept {
	const std::string lower = ToLowerAscii(mime);
	if (lower == "image/jpeg") return L".jpg";
	if (lower == "image/png") return L".png";
	if (lower == "image/webp") return L".webp";
	if (lower == "image/bmp" || lower == "image/x-ms-bmp") return L".bmp";
	if (lower == "image/gif") return L".gif";
	if (!lower.empty()) return nullptr;
	if (bytes.size() >= 3 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF) return L".jpg";
	if (bytes.size() >= 8 && bytes[0] == 0x89 && bytes[1] == 0x50 && bytes[2] == 0x4E && bytes[3] == 0x47) return L".png";
	if (bytes.size() >= 12 && bytes[0] == 'R' && bytes[1] == 'I' && bytes[2] == 'F' && bytes[3] == 'F' &&
		bytes[8] == 'W' && bytes[9] == 'E') return L".webp";
	if (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M') return L".bmp";
	if (bytes.size() >= 4 && bytes[0] == 'G' && bytes[1] == 'I' && bytes[2] == 'F' && bytes[3] == '8') return L".gif";
	return nullptr;
}

struct HttpRequest {
	std::string method;
	std::string path;
	std::string body;
	std::string origin;
	std::string token;
	bool expectContinue = false;
};

bool SendAll(SOCKET socket, const std::string& data) noexcept {
	size_t sent = 0;
	while (sent < data.size()) {
		const int chunk = send(socket, data.data() + sent,
			static_cast<int>(std::min<size_t>(data.size() - sent, 1u << 20)), 0);
		if (chunk <= 0) return false;
		sent += static_cast<size_t>(chunk);
	}
	return true;
}

void SendResponse(SOCKET socket, int status, const std::string& body) noexcept {
	const char* reason = status == 200 ? "OK" : status == 204 ? "No Content" :
		status == 400 ? "Bad Request" : status == 401 ? "Unauthorized" :
		status == 403 ? "Forbidden" : status == 404 ? "Not Found" :
		status == 405 ? "Method Not Allowed" : status == 409 ? "Conflict" :
		status == 413 ? "Payload Too Large" : status == 500 ? "Internal Server Error" : "Service Unavailable";
	std::string response = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
	response += "Content-Type: application/json\r\n";
	response += "Access-Control-Allow-Origin: *\r\n";
	response += "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n";
	response += "Access-Control-Allow-Headers: Content-Type, X-Gallery-Api-Token\r\n";
	response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
	response += "Connection: close\r\n\r\n";
	response += body;
	SendAll(socket, response);
}

// Клиент ушёл до ответа: readable + peek вернул 0 (FIN/полузакрытие) или сброс.
// Тело запроса уже прочитано полностью, новых данных от клиента не ожидается.
bool ClientDisconnected(SOCKET client) noexcept {
	fd_set readSet;
	FD_ZERO(&readSet);
	FD_SET(client, &readSet);
	timeval timeout{};
	if (select(0, &readSet, nullptr, nullptr, &timeout) <= 0) return false;
	char byte = 0;
	const int received = recv(client, &byte, 1, MSG_PEEK);
	if (received == 0) return true;
	if (received == SOCKET_ERROR) {
		const int error = WSAGetLastError();
		return error == WSAECONNRESET || error == WSAECONNABORTED;
	}
	return false;
}

// Фоновая добивка временных файлов абортнутого запроса: пути захвачены по
// значению в момент аборта; декодер отпускает вход после разрушения сессии.
void SpawnTempRetryCleanup(std::vector<fs::path> paths) {
	std::thread([paths = std::move(paths)] {
		for (int attempt = 0; attempt < 100; ++attempt) {
			bool gone = true;
			for (const fs::path& path : paths) {
				if (path.empty()) continue;
				std::error_code ec;
				if (fs::exists(path, ec)) {
					fs::remove(path, ec);
					if (fs::exists(path, ec)) gone = false;
				}
			}
			if (gone) return;
			Sleep(50);
		}
	}).detach();
}

bool ApiPidAlive(uint32_t pid) noexcept {
	if (pid == 0) return false;
	wil::unique_handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
	if (!process) {
		return GetLastError() != ERROR_INVALID_PARAMETER;
	}
	DWORD exitCode = 0;
	if (!GetExitCodeProcess(process.get(), &exitCode)) return true;
	return exitCode == STILL_ACTIVE;
}

// Чистка cache\api при старте сервера: файлы мёртвых pid и старше суток
// (поздняя асинхронная запись после провала могла оставить сироту).
void CleanupApiTempDir(const fs::path& dir) {
	std::error_code ec;
	if (!fs::exists(dir, ec)) return;
	const uint32_t ownPid = GetCurrentProcessId();
	const auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24);
	std::vector<fs::path> stale;
	for (const auto& entry : fs::directory_iterator(dir, ec)) {
		if (ec) break;
		const std::wstring name = entry.path().filename().wstring();
		const size_t prefixLen = name.starts_with(L"in-") ? 3 :
			name.starts_with(L"out-") ? 4 : 0;
		if (prefixLen == 0) continue;
		const size_t pidEnd = name.find(L'-', prefixLen);
		uint32_t pid = 0;
		if (pidEnd != std::wstring::npos) {
			try {
				pid = static_cast<uint32_t>(std::stoul(name.substr(prefixLen, pidEnd - prefixLen)));
			} catch (...) {
				pid = 0;
			}
		}
		bool remove = pid != ownPid && (pid == 0 || !ApiPidAlive(pid));
		if (!remove) {
			std::error_code timeEc;
			const auto written = entry.last_write_time(timeEc);
			if (!timeEc && written < cutoff) remove = true;
		}
		if (remove) stale.push_back(entry.path());
	}
	for (const fs::path& path : stale) {
		fs::remove(path, ec);
	}
}

std::string ErrorJson(const std::string& message) {	std::string escaped;
	escaped.reserve(message.size());
	for (char c : message) {
		if (c == '"') escaped += "\\\"";
		else if (c == '\\') escaped += "\\\\";
		else if (c < 0x20) escaped += ' ';
		else escaped.push_back(c);
	}
	return "{\"error\":\"" + escaped + "\"}";
}

// WIC resize точно в ящик (downscale Lanczos) + энкод jpeg/png в байты.
bool ResizeAndEncode(const std::vector<uint8_t>& pngBytes, uint32_t maxW, uint32_t maxH,
	bool jpeg, int quality, std::vector<uint8_t>& out, uint32_t& outW, uint32_t& outH) noexcept {
	try {
		HGLOBAL copy = GlobalAlloc(GMEM_MOVEABLE, pngBytes.size());
		if (!copy) return false;
		auto freeCopy = wil::scope_exit([&] { if (copy) GlobalFree(copy); });
		void* dst = GlobalLock(copy);
		if (!dst) return false;
		std::memcpy(dst, pngBytes.data(), pngBytes.size());
		GlobalUnlock(copy);

		winrt::com_ptr<IStream> inStream;
		if (FAILED(CreateStreamOnHGlobal(copy, TRUE, inStream.put()))) return false;
		copy = nullptr;

		winrt::com_ptr<IWICImagingFactory> factory;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.put())))) return false;
		winrt::com_ptr<IWICBitmapDecoder> decoder;
		if (FAILED(factory->CreateDecoderFromStream(inStream.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.put()))) return false;
		winrt::com_ptr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, frame.put()))) return false;
		UINT srcW = 0, srcH = 0;
		if (FAILED(frame->GetSize(&srcW, &srcH)) || srcW == 0 || srcH == 0) return false;
		const double scale = std::min({ static_cast<double>(maxW) / srcW, static_cast<double>(maxH) / srcH });
		outW = std::max(1u, static_cast<uint32_t>(std::lround(srcW * scale)));
		outH = std::max(1u, static_cast<uint32_t>(std::lround(srcH * scale)));

		winrt::com_ptr<IWICBitmapSource> source = frame;
		winrt::com_ptr<IWICBitmapScaler> scaler;
		if (outW != srcW || outH != srcH) {
			if (FAILED(factory->CreateBitmapScaler(scaler.put()))) return false;
			if (FAILED(scaler->Initialize(frame.get(), outW, outH, WICBitmapInterpolationModeFant))) return false;
			source = scaler;
		}

		winrt::com_ptr<IStream> outStream;
		if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, outStream.put()))) return false;
		winrt::com_ptr<IWICBitmapEncoder> encoder;
		if (FAILED(factory->CreateEncoder(jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, encoder.put()))) return false;
		if (FAILED(encoder->Initialize(outStream.get(), WICBitmapEncoderNoCache))) return false;
		winrt::com_ptr<IWICBitmapFrameEncode> frameEncode;
		if (jpeg) {
			winrt::com_ptr<IPropertyBag2> properties;
			if (SUCCEEDED(encoder->CreateNewFrame(frameEncode.put(), properties.put())) && properties) {
				VARIANT value;
				VariantInit(&value);
				value.vt = VT_UI1;
				value.bVal = static_cast<UCHAR>(std::clamp(quality, 1, 100));
				PROPBAG2 property{};
				property.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
				property.dwType = VT_UI1;
				properties->Write(1, &property, &value);
				VariantClear(&value);
			}
		} else if (FAILED(encoder->CreateNewFrame(frameEncode.put(), nullptr))) {
			return false;
		}
		if (FAILED(frameEncode->Initialize(nullptr))) return false;
		if (FAILED(frameEncode->SetSize(outW, outH))) return false;
		WICPixelFormatGUID destFormat = GUID_WICPixelFormat24bppBGR;
		if (FAILED(frameEncode->SetPixelFormat(&destFormat))) return false;
		if (FAILED(frameEncode->WriteSource(source.get(), nullptr))) return false;
		if (FAILED(frameEncode->Commit()) || FAILED(encoder->Commit())) return false;

		STATSTG stat{};
		if (FAILED(outStream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0) return false;
		out.resize(static_cast<size_t>(stat.cbSize.QuadPart));
		LARGE_INTEGER zero{};
		if (FAILED(outStream->Seek(zero, STREAM_SEEK_SET, nullptr))) return false;
		ULONG total = 0;
		while (total < out.size()) {
			ULONG chunk = 0;
			if (FAILED(outStream->Read(out.data() + total, static_cast<ULONG>(out.size() - total), &chunk)) || chunk == 0) return false;
			total += chunk;
		}
		return true;
	} catch (...) {
		return false;
	}
}

} // namespace

bool GalleryApiServer::SetEnabled(bool enabled, uint32_t port, std::string token, bool waitForHandlers) {
	std::unique_lock lock(_stateMutex);
	if (enabled == _running.load(std::memory_order_acquire)) {
		_port = port;
		_token = std::move(token);
		if (!enabled && _cleanupThread.joinable()) {
			lock.unlock();
			_cleanupThread.join();
		}
		return enabled ? _running.load(std::memory_order_acquire) : true;
	}
	if (!enabled) {
		// Активный запрос отменяем до остановки listener: UI завершает сессию,
		// воркер просыпается по cv; затем закрываем сокеты и ждём обработчиков.
		try {
			App::Get().Dispatcher().TryEnqueue([] { GalleryService::Get().AbortApiUpscale(); });
		} catch (...) {
		}
		_stopping.store(true, std::memory_order_release);
		if (_listenSocket != ~0ull) {
			shutdown(static_cast<SOCKET>(_listenSocket), SD_BOTH);
			closesocket(static_cast<SOCKET>(_listenSocket));
			_listenSocket = ~0ull;
		}
		_running.store(false, std::memory_order_release);
		const auto shutdownClients = [this] {
			std::lock_guard clientsLock(_clientsMutex);
			for (uint64_t socketHandle : _clients) {
				shutdown(static_cast<SOCKET>(socketHandle), SD_BOTH);
			}
		};
		const auto waitCleaned = [this] {
			std::unique_lock clientsLock(_clientsMutex);
			return _clientsEmpty.wait_for(clientsLock, std::chrono::seconds(3),
				[this] { return _connections.load(std::memory_order_acquire) == 0; });
		};
		if (waitForHandlers) {
			// Синхронный путь (выход приложения): join вне мьютекса состояния
			lock.unlock();
			if (_cleanupThread.joinable()) _cleanupThread.join();
			if (_thread.joinable()) _thread.join();
			shutdownClients();
			if (waitCleaned()) {
				WSACleanup();
			} else {
				// Живые обработчики: Winsock не освобождаем, иначе они упадут на освобождённых ресурсах
				Logger::Get().Warn("API галереи: обработчики не завершились за 3 с, WSACleanup пропущен");
			}
		} else {
			// Тоггл с UI-потока: join и ожидание — в фоне, UI не блокируем.
			// Чистка захватывает поколение сервера и забирает accept-поток себе;
			// повторное включение, пока чистка идёт, получит отказ (см. ниже).
			if (_cleanupThread.joinable()) {
				lock.unlock();
				_cleanupThread.join();
				lock.lock();
			}
			const uint64_t generation = _serverGeneration.load(std::memory_order_acquire);
			_cleanupFinished.store(false, std::memory_order_release);
			std::thread acceptThread = std::move(_thread);
			_cleanupThread = std::thread([this, generation, acceptThread = std::move(acceptThread),
				shutdownClients, waitCleaned]() mutable {
				if (acceptThread.joinable()) acceptThread.join();
				shutdownClients();
				if (!waitCleaned()) {
					Logger::Get().Warn("API галереи: обработчики не завершились за 3 с, WSACleanup пропущен");
				} else if (generation == _serverGeneration.load(std::memory_order_acquire)) {
					WSACleanup();
				}
				_cleanupFinished.store(true, std::memory_order_release);
			});
		}
		_stopping.store(false, std::memory_order_release);
		return true;
	}

	// Предыдущая фоновая чистка ещё идёт: включение отказываем (тоггл откатится),
	// чем ждать её на UI-потоке; повторное включение после чистки сработает.
	// Завершённую чистку (флаг) присоединяем сразу — это не блокировка.
	if (_cleanupThread.joinable()) {
		if (!_cleanupFinished.load(std::memory_order_acquire)) {
			Logger::Get().Warn("API галереи: предыдущая остановка ещё завершается, включение отложите");
			return false;
		}
		lock.unlock();
		_cleanupThread.join();
		lock.lock();
	}

	_port = port;
	_token = std::move(token);
	CleanupApiTempDir(Win32Helper::GetExePath().parent_path() / CommonSharedConstants::CACHE_DIR / L"api");
	WSADATA wsa{};
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
		Logger::Get().Error("API галереи: WSAStartup не удался");
		return false;
	}
	SOCKET listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (listenSocket == INVALID_SOCKET) {
		Logger::Get().Error("API галереи: socket не создан");
		WSACleanup();
		return false;
	}
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_port = htons(static_cast<u_short>(port));
	address.sin_addr.s_addr = 0;
	if (inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1) {
		Logger::Get().Error("API галереи: адрес 127.0.0.1 не распознан");
		closesocket(listenSocket);
		WSACleanup();
		return false;
	}
	if (bind(listenSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
		listen(listenSocket, 16) != 0) {
		Logger::Get().Win32Error(fmt::format("API галереи: порт {} занят или недоступен", port));
		closesocket(listenSocket);
		WSACleanup();
		return false;
	}
	// Поколение растёт только при успешном старте: чистка предыдущей эры
	// (если бы ещё шла) свой WSACleanup по нему не сделает.
	_serverGeneration.fetch_add(1, std::memory_order_acq_rel);
	_listenSocket = listenSocket;
	_stopping.store(false, std::memory_order_release);
	_running.store(true, std::memory_order_release);
	try {
		_thread = std::thread([this] { _Run(); });
	} catch (...) {
		_running.store(false, std::memory_order_release);
		closesocket(listenSocket);
		_listenSocket = ~0ull;
		WSACleanup();
		Logger::Get().Error("API галереи: поток listener не создан");
		return false;
	}
	Logger::Get().Info(fmt::format("API галереи: слушает 127.0.0.1:{}", port));
	return true;
}

void GalleryApiServer::_Run() noexcept {
	try {
		winrt::init_apartment(winrt::apartment_type::multi_threaded);
	} catch (...) {
	}
	while (!_stopping.load(std::memory_order_acquire)) {
		sockaddr_in clientAddress{};
		int clientSize = sizeof(clientAddress);
		SOCKET client = accept(static_cast<SOCKET>(_listenSocket),
			reinterpret_cast<sockaddr*>(&clientAddress), &clientSize);
		if (client == INVALID_SOCKET) break;
		if (_connections.fetch_add(1, std::memory_order_acq_rel) >= MAX_CONNECTIONS) {
			SendResponse(client, 503, ErrorJson("too many connections"));
			closesocket(client);
			_connections.fetch_sub(1, std::memory_order_acq_rel);
			continue;
		}
		{
			std::lock_guard clientsLock(_clientsMutex);
			_clients.push_back(static_cast<uint64_t>(client));
		}
		try {
			std::thread([this, client] {
				_HandleClient(client);
				{
					std::lock_guard clientsLock(_clientsMutex);
					std::erase(_clients, static_cast<uint64_t>(client));
				}
				_connections.fetch_sub(1, std::memory_order_acq_rel);
				_clientsEmpty.notify_all();
			}).detach();
		} catch (...) {
			{
				std::lock_guard clientsLock(_clientsMutex);
				std::erase(_clients, static_cast<uint64_t>(client));
			}
			closesocket(client);
			_connections.fetch_sub(1, std::memory_order_acq_rel);
			_clientsEmpty.notify_all();
		}
	}
}

void GalleryApiServer::_HandleClient(uint64_t clientHandle) noexcept {
	const SOCKET client = static_cast<SOCKET>(clientHandle);
	const auto closeClient = wil::scope_exit([client] { closesocket(client); });
	try {
		winrt::init_apartment(winrt::apartment_type::multi_threaded);
	} catch (...) {
	}

	HttpRequest request;
	std::string buffer;
	char chunk[8192];
	size_t headerEnd = std::string::npos;
	while (headerEnd == std::string::npos) {
		const int received = recv(client, chunk, sizeof(chunk), 0);
		if (received <= 0) return;
		buffer.append(chunk, static_cast<size_t>(received));
		if (buffer.size() > MAX_HEADER_BYTES && buffer.find("\r\n\r\n") == std::string::npos) {
			SendResponse(client, 413, ErrorJson("headers too large"));
			return;
		}
		headerEnd = buffer.find("\r\n\r\n");
	}
	const std::string headerText = buffer.substr(0, headerEnd);
	std::string body = buffer.substr(headerEnd + 4);

	{
		std::istringstream stream(headerText);
		std::string line;
		std::getline(stream, line);
		std::istringstream first(line);
		first >> request.method >> request.path;
		size_t contentLength = 0;
		bool hasLength = false;
		while (std::getline(stream, line)) {
			const size_t colon = line.find(':');
			if (colon == std::string::npos) continue;
			const std::string name = ToLowerAscii(TrimAscii(std::string_view(line).substr(0, colon)));
			const std::string value = TrimAscii(std::string_view(line).substr(colon + 1));
			if (name == "content-length") {
				contentLength = static_cast<size_t>(std::strtoull(value.c_str(), nullptr, 10));
				hasLength = true;
			} else if (name == "origin") {
				request.origin = value;
			} else if (name == "x-gallery-api-token") {
				request.token = value;
			} else if (name == "expect") {
				request.expectContinue = ToLowerAscii(value).find("100-continue") != std::string::npos;
			}
		}
		if (request.expectContinue) {
			SendAll(client, "HTTP/1.1 100 Continue\r\n\r\n");
		}
		if (hasLength && contentLength > MAX_BODY_BYTES) {
			SendResponse(client, 413, ErrorJson("body too large"));
			return;
		}
		while (body.size() < contentLength) {
			const int received = recv(client, chunk, sizeof(chunk), 0);
			if (received <= 0) return;
			body.append(chunk, static_cast<size_t>(received));
		}
		body.resize(contentLength);
	}

	if (request.method == "OPTIONS") {
		SendResponse(client, 204, "");
		return;
	}
	if (request.method == "GET" && request.path.rfind("/health", 0) == 0) {
		SendResponse(client, 200, "{\"ok\":true}");
		return;
	}
	if (request.method != "POST" || request.path.rfind("/upscale", 0) != 0) {
		SendResponse(client, 404, ErrorJson("not found"));
		return;
	}

	if (!request.origin.empty() && request.origin != "https://vk.com" && request.origin != "https://vk.ru") {
		SendResponse(client, 403, ErrorJson("origin not allowed"));
		return;
	}
	if (!_token.empty() && request.token != _token) {
		SendResponse(client, 401, ErrorJson("bad token"));
		return;
	}

	std::unique_lock execLock(_execMutex, std::try_to_lock);
	if (!execLock.owns_lock()) {
		SendResponse(client, 409, ErrorJson("busy: another upscale is running"));
		return;
	}

	using namespace winrt::Windows::Data::Json;
	JsonObject json;
	if (!JsonObject::TryParse(winrt::hstring(StrHelper::UTF8ToUTF16(body)), json)) {
		SendResponse(client, 400, ErrorJson("invalid JSON"));
		return;
	}
	std::string imageText;
	try {
		imageText = winrt::to_string(json.GetNamedString(L"image"));
	} catch (...) {
		SendResponse(client, 400, ErrorJson("missing image"));
		return;
	}
	const auto readNumber = [&json](const wchar_t* name, double fallback) {
		try {
			return json.GetNamedNumber(name, fallback);
		} catch (...) {
			return -1.0;
		}
	};
	const double maxWidthD = readNumber(L"maxWidth", 1536.0);
	const double maxHeightD = readNumber(L"maxHeight", 1536.0);
	const double qualityD = readNumber(L"quality", 85.0);
	if (maxWidthD < 16 || maxWidthD > 8192 || maxHeightD < 16 || maxHeightD > 8192 ||
		qualityD < 1 || qualityD > 100) {
		SendResponse(client, 400, ErrorJson("invalid size or quality"));
		return;
	}
	std::string format = "jpeg";
	std::string upscaler;
	try {
		if (json.HasKey(L"format")) format = ToLowerAscii(winrt::to_string(json.GetNamedString(L"format")));
		if (json.HasKey(L"upscaler")) upscaler = winrt::to_string(json.GetNamedString(L"upscaler"));
	} catch (...) {
		SendResponse(client, 400, ErrorJson("invalid format or upscaler"));
		return;
	}
	if (format != "jpeg" && format != "png") {
		SendResponse(client, 400, ErrorJson("format must be jpeg or png"));
		return;
	}
	static const std::vector<std::string> knownUpscalers{ "", "vsr", "vsr-deblur", "acnet", "anime", "pixelated", "original" };
	if (std::ranges::find(knownUpscalers, ToLowerAscii(upscaler)) == knownUpscalers.end()) {
		SendResponse(client, 400, ErrorJson("unknown upscaler"));
		return;
	}

	std::string mime;
	std::string base64;
	if (imageText.rfind("data:", 0) == 0) {
		const size_t comma = imageText.find(',');
		if (comma == std::string::npos) {
			SendResponse(client, 400, ErrorJson("invalid data URL"));
			return;
		}
		const std::string meta = imageText.substr(5, comma - 5);
		const size_t semicolon = meta.find(';');
		mime = ToLowerAscii(semicolon == std::string::npos ? meta : meta.substr(0, semicolon));
		base64 = imageText.substr(comma + 1);
	} else {
		base64 = imageText;
	}
	std::vector<uint8_t> imageBytes = Base64Decode(base64);
	const wchar_t* ext = ImageExtensionFor(mime, imageBytes);
	if (imageBytes.empty() || !ext) {
		SendResponse(client, 400, ErrorJson("not a supported image"));
		return;
	}

	const fs::path dir = Win32Helper::GetExePath().parent_path() / CommonSharedConstants::CACHE_DIR / L"api";
	std::error_code ec;
	fs::create_directories(dir, ec);
	const fs::path inputFile = dir / fmt::format(L"in-{}-{}{}", GetCurrentProcessId(), GetTickCount64(), ext);
	std::shared_ptr<GalleryService::ApiUpscaleRequest> apiRequest;
	// Входным файлом после старта владеет UI-сессия (удаляет после остановки
	// фото-сессии); сервер чистит только выходной файл, если он остался.
	const auto removeTemps = wil::scope_exit([&] {
		if (apiRequest && !apiRequest->savedFile.empty()) {
			std::error_code removeEc;
			fs::remove(apiRequest->savedFile, removeEc);
		}
	});
	{
		std::ofstream file(inputFile, std::ios::binary | std::ios::trunc);
		if (!file) {
			SendResponse(client, 500, ErrorJson("cannot write temp file"));
			return;
		}
		file.write(reinterpret_cast<const char*>(imageBytes.data()), static_cast<std::streamsize>(imageBytes.size()));
		if (!file) {
			SendResponse(client, 500, ErrorJson("cannot write temp file"));
			return;
		}
	}

	apiRequest = std::make_shared<GalleryService::ApiUpscaleRequest>();
	apiRequest->inputFile = inputFile;
	apiRequest->upscaler = StrHelper::UTF8ToUTF16(upscaler);
	apiRequest->box = { static_cast<LONG>(maxWidthD), static_cast<LONG>(maxHeightD) };
	apiRequest->generation = _nextGeneration.fetch_add(1, std::memory_order_relaxed);

	const auto taskStarted = std::chrono::steady_clock::now();
	Logger::Get().Info(fmt::format("API галереи: задача {} старт", apiRequest->generation));
	Logger::Get().Flush();
	const bool posted = App::Get().Dispatcher().TryEnqueue([apiRequest] {
		GalleryService::Get().BeginApiUpscale(apiRequest);
	});
	if (!posted) {
		std::error_code removeEc;
		fs::remove(inputFile, removeEc);
		SendResponse(client, 500, ErrorJson("cannot queue upscale"));
		return;
	}

	{
		std::unique_lock lock(apiRequest->mutex);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(130);
		while (!apiRequest->done) {
			if (apiRequest->cv.wait_for(lock, std::chrono::milliseconds(100)) == std::cv_status::timeout) {
				if (ClientDisconnected(client)) {
					const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - taskStarted).count();
					Logger::Get().Info(fmt::format(
						"API галереи: клиент отключился, задача {}, через {} мс — аборт",
						apiRequest->generation, elapsed));
					apiRequest->cancelled.store(true, std::memory_order_release);
					try {
						App::Get().Dispatcher().TryEnqueue([] { GalleryService::Get().AbortApiUpscale("client disconnected"); });
					} catch (...) {
					}
					std::vector<fs::path> temps{ inputFile };
					if (!apiRequest->plannedSaveFile.empty()) {
						temps.push_back(apiRequest->plannedSaveFile);
						fs::path alt = apiRequest->plannedSaveFile;
						alt.replace_extension(inputFile.extension());
						temps.push_back(alt);
					}
					SpawnTempRetryCleanup(std::move(temps));
					execLock.unlock();
					Logger::Get().Info(fmt::format(
						"API галереи: слот освобождён, задача {}, итого {} мс",
						apiRequest->generation,
						std::chrono::duration_cast<std::chrono::milliseconds>(
							std::chrono::steady_clock::now() - taskStarted).count()));
					Logger::Get().Flush();
					return;
				}
				if (_stopping.load(std::memory_order_acquire)) {
					apiRequest->cancelled.store(true, std::memory_order_release);
					App::Get().Dispatcher().TryEnqueue([] { GalleryService::Get().AbortApiUpscale("server stopping"); });
					SendResponse(client, 503, ErrorJson("server stopping"));
					return;
				}
				if (std::chrono::steady_clock::now() > deadline) {
					apiRequest->cancelled.store(true, std::memory_order_release);
					App::Get().Dispatcher().TryEnqueue([] { GalleryService::Get().AbortApiUpscale("upscale timeout"); });
					SendResponse(client, 500, ErrorJson("upscale timeout"));
					return;
				}
			}
		}
	}
	if (!apiRequest->ok) {
		if (apiRequest->error.starts_with("busy:")) {
			// Сессия так и не стартовала — входным файлом владеет сервер
			std::error_code removeEc;
			fs::remove(inputFile, removeEc);
		}
		const int status = apiRequest->error.starts_with("busy:") ? 409 :
			apiRequest->error.starts_with("unknown upscaler") ? 400 :
			apiRequest->error.starts_with("unavailable:") || apiRequest->error.starts_with("server stopping") ? 503 : 500;
		SendResponse(client, status, ErrorJson(apiRequest->error));
		return;
	}

	std::vector<uint8_t> savedBytes;
	{
		std::ifstream file(apiRequest->savedFile, std::ios::binary);
		if (!file) {
			SendResponse(client, 500, ErrorJson("upscaled file missing"));
			return;
		}
		file.seekg(0, std::ios::end);
		savedBytes.resize(static_cast<size_t>(file.tellg()));
		file.seekg(0, std::ios::beg);
		file.read(reinterpret_cast<char*>(savedBytes.data()), static_cast<std::streamsize>(savedBytes.size()));
		if (!file) {
			SendResponse(client, 500, ErrorJson("cannot read upscaled file"));
			return;
		}
	}
	std::error_code removeEc;
	fs::remove(apiRequest->savedFile, removeEc);

	std::vector<uint8_t> encoded;
	uint32_t outW = 0, outH = 0;
	const bool jpeg = format == "jpeg";
	if (!ResizeAndEncode(savedBytes, static_cast<uint32_t>(maxWidthD), static_cast<uint32_t>(maxHeightD),
		jpeg, static_cast<int>(qualityD), encoded, outW, outH)) {
		SendResponse(client, 500, ErrorJson("encode failed"));
		return;
	}
	const std::string dataUrl = std::string("data:image/") + (jpeg ? "jpeg" : "png") +
		";base64," + Base64Encode(encoded);
	if (ClientDisconnected(client)) {
		Logger::Get().Info(fmt::format(
			"API галереи: клиент отключился перед ответом, задача {}, итого {} мс",
			apiRequest->generation,
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - taskStarted).count()));
		Logger::Get().Flush();
		return;
	}
	SendResponse(client, 200,
		"{\"image\":\"" + dataUrl + "\",\"width\":" + std::to_string(outW) +
		",\"height\":" + std::to_string(outH) + "}");
}

} // namespace GMagpie
