#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace GMagpie {

// Локальный HTTP API апскейла (только 127.0.0.1): POST /upscale принимает
// картинку data URL в JSON и возвращает апскейлнутую data URL. Включается
// галочкой в настройках галереи (по умолчанию выключен); живёт в полном
// экземпляре GMagpie, lite-галерея сервер не поднимает.
class GalleryApiServer {
public:
	static GalleryApiServer& Get() noexcept;
	// true — сервер в нужном состоянии (слушается/остановлен); false — старт не удался.
	// waitForHandlers=false (тоггл с UI-потока): остановка listener синхронна, а join
	// accept-потока и ожидание обработчиков уходят в фоновую чистку.
	bool SetEnabled(bool enabled, uint32_t port, std::string token, bool waitForHandlers = true);
	bool IsRunning() const noexcept { return _running.load(std::memory_order_acquire); }

private:
	GalleryApiServer() = default;
	void _Run() noexcept;
	void _HandleClient(uint64_t client) noexcept;

	std::atomic<bool> _running{ false };
	std::atomic<bool> _stopping{ false };
	std::atomic<uint64_t> _nextGeneration{ 1 };
	std::atomic<int> _connections{ 0 };
	std::mutex _execMutex;
	std::mutex _stateMutex;
	// Активные клиентские сокеты: закрытие на остановке будит recv обработчиков;
	// _connections==0 ждём через _clientsEmpty, detached-потоки при teardown не висят.
	std::mutex _clientsMutex;
	std::vector<uint64_t> _clients;
	std::condition_variable _clientsEmpty;
	// Фоновая чистка после выключения (тоггл): присоединяется перед новым стартом и в _Uninitialize
	std::thread _cleanupThread;
	std::atomic<bool> _cleanupFinished{ true };
	std::atomic<uint64_t> _serverGeneration{ 0 };
	uint64_t _listenSocket{ ~0ull };
	std::thread _thread;
	uint32_t _port = 48123;
	std::string _token;
};

}
