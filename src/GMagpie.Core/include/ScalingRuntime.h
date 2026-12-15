#pragma once
#include "Event.h"
#include <future>
#include <memory>
#include <optional>

namespace GMagpie {

struct EffectOption;
struct FrameRefreshSettings;
struct SessionPerformanceSettings;
struct ToolbarShortcutLabels;
struct SessionWindowIdentity;
enum class OverlayAction;
enum class ScreenshotContent : uint32_t;

enum class ScalingState {
	Idle,
	Starting,
	Scaling,
	Stopping,
	Waiting
};

class ScalingRuntime {
public:
	ScalingRuntime();
	~ScalingRuntime();

	bool Start(HWND hwndSrc, struct ScalingOptions&& options, bool force);

	void ToggleScaling(bool isWindowedMode);

	void SwitchToolbarState();
	void InvokeOverlayAction(OverlayAction action);

	// В фото-сессии — сменить фотографию; в остальных состояниях игнорируется
	void RequestPhotoFile(std::wstring path);

	// В фото-сессии — намёк заранее декодировать следующую фотографию; в остальных состояниях игнорируется
	void RequestPhotoPrefetch(std::wstring path);

	// Фото-сессия: «Сохранить как» - апскейл показываемой страницы (sourcePath) в файл savePath
	void SavePhotoUpscaled(std::filesystem::path savePath, std::wstring sourcePath, bool quiet = false);
	void CopyPhotoUpscaled(std::wstring sourcePath);
	void CopyPhotoOriginal(std::wstring sourcePath);
		// Готовность страницы для API-сессии спрашивается на scaling-потоке (владелец метаданных кадра)
		bool QueryPhotoApiReadiness(uint64_t page, std::shared_ptr<std::promise<int>> promise);
	// Предыдущее выходное окно ещё завершает retirement (новый старт ScalingWindow отклонит)
	bool IsWindowRetiring() const;
	// Idle рантайма и отсутствие retirement — одной задачей на scaling-потоке (1/0 в promise)
	bool QueryScalingIdle(std::shared_ptr<std::promise<int>> promise);
		// Контекстное меню галереи открыто: курсор на это время отпускается из захвата
		void SetPhotoMenuOpen(bool value);
	// Удержать последний кадр вместо оригинала новой страницы (автопереход галереи)
	void SetPhotoHoldOriginal(bool value);
	// Compare активен: удержание не подавляет оригинал, автопереход отменяется
	bool IsPhotoPassThroughActive();

	void Stop();
	// Main-thread system-key notification; cancels pending fullscreen restarts too.
	bool StopForTaskSwitch();
	void UpdateFrameRefreshSettings(FrameRefreshSettings settings, std::optional<bool> simpleMode = std::nullopt,
		bool policyChanged = false, std::optional<bool> rtssContentSync = std::nullopt);
	void UpdateSessionPerformanceSettings(const SessionPerformanceSettings& settings,
		std::optional<bool> simpleMode = std::nullopt, bool policyChanged = false);
	void UpdateToolbarShortcutLabels(ToolbarShortcutLabels labels);
	void UpdateScreenshotContent(ScreenshotContent content);
	void UpdateMainUI(SessionWindowIdentity identity);

	uint32_t RunId() const noexcept;
	bool IsSessionWindowedMode() const noexcept;
	void UpdateEffectParameterFromSettings(uint32_t modeIdx, std::wstring modeName,
		uint32_t effectIdx, EffectOption effect, std::string parameter, float value);

	bool RestartWithEffectParameters(
		HWND hwndSource,
		HWND hwndScaling,
		uint32_t scalingRunId,
		std::vector<EffectOption>&& effects,
		FrameRefreshSettings frameRefresh,
		bool softRestart = false
	);
	bool RestartWithEffectParameters(
		HWND hwndSource,
		HWND hwndScaling,
		uint32_t scalingRunId,
		std::vector<EffectOption>&& effects,
		SessionPerformanceSettings performance,
		bool softRestart = false
	);

	ScalingState State() const noexcept {
		return _state.load(std::memory_order_relaxed);
	}

	// 调用者应处理线程同步
	MultithreadEvent<ScalingState> StateChanged;

private:
	void _ScalingThreadProc() noexcept;

	// 确保 _dispatcher 完成初始化
	const winrt::DispatcherQueue& _Dispatcher() noexcept;

	void _State(ScalingState value);

	std::thread _scalingThread;

	winrt::DispatcherQueue _dispatcher{ nullptr };
	std::atomic<bool> _dispatcherInitialized = false;
	// 只能在主线程访问，省下检查 _dispatcherInitialized 的开销
	bool _dispatcherInitializedCache = false;

	std::atomic<ScalingState> _state = ScalingState::Idle;
	std::atomic<uint64_t> _commandGeneration = 0;
	std::atomic<bool> _quitting = false;
	// Номер последней заявки на перезапуск цепи: все более ранние заявки в очереди пропускаются
	std::atomic<uint64_t> _restartSerial = 0;
};

}
