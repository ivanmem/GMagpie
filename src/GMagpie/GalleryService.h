#pragma once
#include "Event.h"
#include "ScalingOptions.h"
#include <array>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>
#include <wil/resource.h>

namespace GMagpie {

// Почему показ не удалось начать. Причины разные и действия у них разные:
// «выбрать другую папку», «дождаться конца масштабирования» и т.д.
enum class GalleryStartFailure {
	None,
	NoImages,
	SessionBusy,
	Other
};

// Что означает клавиша галереи. Чистое сопоставление — реализация в DecideGalleryKey
// (GalleryService.cpp), проверяется тестами на CPU без показа. Пока открыто контекстное
// меню, клавиши принадлежат ему, а не этому сопоставлению.
enum class GalleryKeyAction {
	PassThrough,    // не наша — пусть достанется обычным приложениям
	PagePrev,       // ← / ↑
	PageNext,       // → / ↓
	First,          // Home
	Last,           // End
	TogglePause,    // Space
	OpenMenu,       // Num6 — контекстное меню (как правая кнопка мыши)
	DeletePhoto,    // Delete — удалить файл текущей фотографии в корзину
	FavoritePhoto,  // Insert — переместить фото в папку избранного
	Stop,           // Esc / F11
};

// Фотогалерея поверх фото-сессии ScalingService: плейлист по папке (включая
// подпапки), листание стрелками/колесом мыши, автолистание раз в N секунд со
// сбросом отсчёта при ручном ходе, пауза (Space), выход (Esc) и список
// апскейлеров по Num6 (в нём выбор стрелками, закрытие — повторным Num6,
// Esc или F11). Клавиши и колесо перехватываются
// глобальными низкоуровневыми хуками только пока окно галереи в фокусе — вне
// фокуса ввод уходит обычным приложениям, а клик по фото возвращает фокус
// галерее. Все методы — с UI-потока. Папка и страница последней сессии
// сохраняются в конфигурации, чтобы с них можно было продолжить просмотр.
// Поддерживаемый ли растровый формат (по расширению, регистр не важен)
bool IsSupportedPhoto(std::wstring_view path);

// Интервал слайдшоу - секунды с дробью: 0 выключает автолистание, положительное
// меньше 0,1 поднимается до 0,1, больше 3600 - 3600; не-число и отрицательное - 0.
// Одна нормализация на всех входах (CLI, главная страница, окно галереи).
double NormalizeGalleryInterval(double seconds) noexcept;
// Разбор интервала из текста («1,5» = «1.5», пробелы по краям); мусор и
// отрицательное - nullopt.
std::optional<double> ParseGalleryInterval(std::wstring_view text);

class GalleryService {
public:
	static GalleryService& Get() noexcept {
		static GalleryService instance;
		return instance;
	}

	GalleryService(const GalleryService&) = delete;
	GalleryService(GalleryService&&) = delete;

	// intervalSeconds = 0 — автолистание выключено; scalingModeIdx = -1 — режим из профиля;
	// startIndex — первая страница (0), нужен для восстановления прошлой сессии
	// openFile — открыть одно фото «как в обычных галереях»: плейлист из его папки (без подпапок),
	// старт со страницы этого файла; startIndex при этом игнорируется
	bool Start(std::wstring folder, double intervalSeconds, int scalingModeIdx, size_t startIndex = 0,
		std::wstring openFile = {});
	// Открыть файл в этом экземпляре: идущий показ переключается на его папку без перезапуска сессии,
	// остановленный - стартует. Вызывается из окна приёма файлов от второго запуска
	void OpenFile(std::wstring file);
	// Окно приёма (message-only): второй запуск «GMagpie.exe <файл>» шлёт сюда путь через WM_COPYDATA
	void CreateIpcWindow();
	// Передать файл уже запущенному экземпляру галереи; false - никто не ответил
	static bool ForwardToRunning(std::wstring_view file);
	// Пункт «Открыть в галерее» в контекстном меню Проводника и запись в «Открыть с помощью» для
	// всех поддерживаемых форматов (HKCU, без прав администратора); enable=false — убрать
	static bool RegisterShell(bool enable);
	// Зарегистрирован ли пункт (по ключу команды для первого формата)
	static bool IsShellRegistered();
	// Продолжить прошлый просмотр: папка и страница из сохранённого состояния
	bool StartLast(double intervalSeconds);
	// Локальный API: состояние одного запроса апскейла (сервер ждёт done на cv)
	struct ApiUpscaleRequest {
		std::filesystem::path inputFile;
		std::wstring upscaler;
		SIZE box{};
		uint64_t generation = 0;
		uint64_t pageId = 0;
		// Запланированный выходной файл (ставит BeginApiUpscale до старта сессии)
		std::filesystem::path plannedSaveFile;
		std::filesystem::path savedFile;
		std::mutex mutex;
		std::condition_variable cv;
		bool done = false;
		bool ok = false;
		std::string error;
		// Обработчик сервера ушёл без ответа до исполнения Begin (дисконнект/
		// остановка/смена порта): сессию для такого запроса не стартуем
		std::atomic<bool> cancelled{ false };
	};
	// Начать скрытую API-сессию на UI-потоке; запрос завершается в done/ok/error
	bool BeginApiUpscale(std::shared_ptr<ApiUpscaleRequest> request);
	// Включить/выключить локальный API: false — настройка не сохранена (старт не удался)
	bool SetApiServerEnabled(bool enabled);
	// Сменить порт API: при включённом сервере — синхронный перезапуск с откатом на старый порт; false — новый порт не применён
	bool SetApiServerPort(uint32_t port);
	// Прервать текущий API-запрос (сервер останавливается): сессия стопится, запрос получает ошибку
	void AbortApiUpscale(std::string_view reason = "server stopping");
	bool IsApiSession() const noexcept { return _apiSession; }
	// Картинка из буфера обмена (Ctrl+V в главном окне): временный файл и показ
	// без сохранения сессии — «Продолжить» не перезаписывается. UI-поток.
	bool StartClipboardImage();
	void Stop();
	bool IsRunning() const noexcept { return _running; }
	// Позиция показа для главной страницы (соседствует с кнопкой «Продолжить»):
	// страница с единицы и всего файлов, как в строке состояния показа; 0 — показа нет.
	// Пока большой альбом только обходится (Scanning), прогресса ещё нет.
	size_t ProgressIndex() const noexcept { return _startState == StartState::Showing ? _index + 1 : 0; }
	size_t ProgressTotal() const noexcept { return _startState == StartState::Showing ? _playlist.size() : 0; }
	// (страница, всего) после каждой смены страницы; (0, 0) при остановке. UI-поток.
	Event<size_t, size_t> ProgressChanged;
	// Поздний провал: Start вернул true (Scanning), но показ так и не начался
	// (скан с нулём файлов или не удалось запустить фото-сессию). UI-поток.
	Event<GalleryStartFailure> StartFailure;
	// Интервал изменён окном галереи (секунды с дробью): главная страница обновляет поле
	Event<double> IntervalChanged;
	// Причина последнего неудачного Start/StartLast
	GalleryStartFailure LastStartFailure() const noexcept { return _lastStartFailure; }

private:
	GalleryService() = default;

	// Idle - показа нет; Scanning - большой альбом обходится в фоне, первая пачка
	// ещё не показана; Showing - показ идёт (фоновый досчёт может продолжаться).
	enum class StartState { Idle, Scanning, Showing };

	void _BuildPlaylist(const std::wstring& folder, bool recursive);
	// Переключить показ на другую папку без перезапуска фото-сессии (подмена плейлиста)
	void _SwitchAlbumTo(const std::wstring& path);
	void _ShowCurrent();
	// Всё после запроса страницы: лог, строка состояния, предзагрузка, позиция, прогресс
	void _PresentCurrentPage();
	// Подготовленная страница стала текущей: обновить UI и позицию без повторного запроса
	void _CommitPendingPage();
	// Отменить подготовку следующей страницы; restoreCurrent - вернуть запрос на показанную
	void _CancelPendingAuto(bool restoreCurrent);
	void _PersistSession(bool force) noexcept;
	// Внутренняя остановка показа (публичный Stop подавлен при API-сессии)
	void _StopNow();
	void _CompleteApiRequest(const std::shared_ptr<ApiUpscaleRequest>& request, bool ok, std::string error);
	void _FailApiRequest(const std::shared_ptr<ApiUpscaleRequest>& request, const std::string& error);
	void _ApiTimerTick();
	int _MapApiUpscaler(const std::wstring& name);
	void _PrefetchNext();
	void _UpdateStatusOverlay();
	void _ResetAutoTimer();
	void _SetPaused(bool paused);
	// Не готово - продлить ожидание апскейла (опрос 100 мс); true - переключать рано
	bool _WaitForUpscale(bool ready);
	// Создать таймер автолистания, если он нужен и его ещё нет (после интервала 0
	// таймер освобождён, а пауза/возобновление должны вернуть автолистание).
	// false - создать не удалось (ошибка уже в логе).
	bool _EnsureAutoTimer();
	// Применить новый интервал: остановить таймер, пересоздать/перенастроить,
	// запустить при !_paused, при 0 освободить. В конце испускает IntervalChanged.
	void _ApplyInterval(double seconds);
	// Модальное окно настроек слайдшоу (pageMode=false) или ввода страницы
	// (pageMode=true). Блокирует хуки/досчёт на время вложенного цикла.
	void _ShowSettingsDialog(bool pageMode);
	// Отложенная задача из хука: открыть ввод номера страницы
	void _OpenPageInput();
	// Перейти на страницу (с нуля) с той же проверкой декодируемости, что у resume
	void _GoToPage(size_t page);
	// Таймер наведения на счётчик и подсветка
	void _EnsureHoverTimer();
	void _UpdateCounterHover(POINT pt);
	// Показ стартовал: поднять окно фото и активировать его, если пользователь не ушёл
	void _OnScalingStarted() noexcept;
	void _BringPhotoToForeground() noexcept;

	// --- Диагностика повреждения кучи (настройка GalleryHeapChecks) ---------
	// Крошка операции: POD с seq-lock, чтобы читать её из обработчика исключения
	// без блокировок и аллокаций. Пишет только UI-поток.
	enum class BreadcrumbOp : uint32_t { ShowPage = 1, Upscaler, Pause, Settings };
	static constexpr size_t BREADCRUMB_PATH = 200;
	struct Breadcrumb {
		std::atomic<uint64_t> sequence{ 0 };  // нечётный - пишется, чётный - готово
		uint64_t tick = 0;
		uint32_t page = 0;
		uint32_t total = 0;
		uint32_t operation = 0;
		wchar_t path[BREADCRUMB_PATH] = {};
	};
	static constexpr uint32_t BREADCRUMB_COUNT = 32;
	void _RecordBreadcrumb(BreadcrumbOp op, std::wstring_view path) noexcept;
	void _SetHeapChecks(bool enabled);

	void _StartHeapChecks();
	void _StopHeapChecks();
	void _HeapCheckThreadProc(std::stop_token stop) noexcept;
	static LONG CALLBACK _VectoredHandler(EXCEPTION_POINTERS* info) noexcept;
	static LONG WINAPI _UnhandledFilter(EXCEPTION_POINTERS* info) noexcept;
	static void _WriteDiagnosticReport(uint32_t code, const void* address, const wchar_t* kind) noexcept;
	bool _IsSessionForeground() const noexcept;
	bool _TryFocusFromPhotoClick(POINT pt) noexcept;
	bool _IsClickOnPhoto(POINT pt) const noexcept;
	// Выбрать апскейлер по позиции списка (-1 - оригинал профиля, иначе индекс в _upscalerCycle).
	// true - желаемое состояние достигнуто или перезапуск поставлен в очередь
	bool _ApplyUpscaler(int position, bool silent = false);
	// Применить отложенный на старте выбор апскейлера, если сейчас можно
	bool _TryApplyPendingUpscaler();
	// Подготовить снимок цепи профиля и убрать его эффект из цикла; false - применять нечего
	bool _EnsureUpscalerSnapshot();
	// Delete: текущий файл в корзину, плейлист и страница — следом за ним
	void _DeleteCurrentPhoto(bool toFavorites = false);
	// «Сохранить как»: диалог выбора файла, затем апскейл текущей страницы в PNG
	void _SaveCurrentAs(HWND owner);
	// «Копировать в буфер» из меню: выбранный вариант апскейла / оригинал текущей страницы
	void _CopyCurrentUpscaled();
	void _CopyCurrentOriginal();
	// На время модального SHFileOperationW блокирует реентер навигации/удаления из
	// LL-хуков и таймера (они живут на том же UI-потоке во время насоса сообщений)
	bool _deleting = false;
	// Контекстное меню (правая кнопка, Num6): апскейлеры, пауза, удаление, выход. Модальное:
	// вызывать из очереди диспетчера, не из LL-хука
	void _ShowContextMenu(POINT screenPoint, bool atCursor);
	void _Navigate(long long delta);
	void _Cleanup() noexcept;
	// Запуск показа по уже собранному плейлисту (вынесенные строки старой Start):
	// сессия, хуки, таймер автолистания, строка состояния. Идемпотентен.
	bool _StartShowFromPlaylist();
	// Фоновый обход альбома и его таймер слияния; false - таймер не создан
	bool _StartBackgroundScan();
	// Один тик слияния: не больше 2000 путей, затем, если обход кончился, финал
	void _MergeScan();
	// Финальная сортировка, однократное восстановление страницы, остановка таймера
	void _FinishScan();
	// Поздний провал старта - подписчикам главной страницы (StartFailure)
	void _InvokeStartFailure();

	static LRESULT CALLBACK _KeyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam);
	static LRESULT CALLBACK _MouseHookProc(int nCode, WPARAM wParam, LPARAM lParam);
	void _OnKeyAction(GalleryKeyAction action);
	void _OnMouseWheel(short wheelDelta);

	StartState _startState = StartState::Idle;
	bool _running = false;
	// Параметры Start, которые нужны отложенному показу из Scanning
	int _startScalingModeIdx = -1;
	// Страница прошлой сессии: применяется один раз после финальной сортировки,
	// только если пользователь ещё не листал (и это не openFile)
	size_t _pendingResumeIndex = 0;
	bool _userNavigated = false;
	// Пусто при обычном открытии папки; для openFile переход к прошлой странице запрещён
	std::wstring _openFile;
	// Галерея сама запустила фото-сессию - только её и можно останавливать
	bool _photoSessionStarted = false;
	// Уже известные плейлисту пути (UI-поток): дедупликация фонового досчёта
	std::unordered_set<std::wstring> _knownPaths;
	struct PlaylistScan;
	std::shared_ptr<PlaylistScan> _scan;
	winrt::DispatcherQueueTimer _mergeTimer{ nullptr };
	// Троттлинг ProgressChanged при частых срезах досчёта
	uint32_t _lastMergeProgressTick = 0;
	// Обновление строки состояния уже стоит в очереди диспетчера (одно на серию нажатий)
	bool _statusUpdateQueued = false;
	bool _paused = false;
	size_t _index = 0;
	// Направление последнего перелистывания (+1/−1): по нему предзагружаем следующий кадр
	int _stepDirection = 1;
	double _intervalSeconds = 0;
	std::wstring _folder;
	// Показ картинки из буфера обмена: сессия не сохраняется (см. _PersistSession),
	// файл удаляется после остановки фото-сессии (см. Stop)
	bool _clipboardSession = false;
	std::filesystem::path _clipboardFile;
	std::filesystem::path _clipboardPendingDelete;
	std::vector<std::wstring> _playlist;
	// Опросы ожидания апскейла перед автопереходом (см. Tick таймера)
	uint32_t _upscaleWaitedTicks = 0;
	// Сколько страниц подряд пропущено из-за неготового апскейла: обход альбома
	// не должен длиться вечно
	uint32_t _autoSkipCount = 0;
	// Готовится следующая страница автоперехода: её путь и удержание кадра
	std::wstring _pendingAutoPath;
	// Последняя сохранённая позиция: быстрое листание не должно писать конфиг на каждом кадре
	uint32_t _lastPersistTick = 0;
	GalleryStartFailure _lastStartFailure = GalleryStartFailure::None;
	// Накопитель хода колеса: плавные колёса присылают доли щелчка, листаем по щелчку
	int _wheelAccum = 0;

	// Цикл апскейлеров: _originalFirst — копия рабочей цепи до первой замены,
	// _cyclePos = -1 — активен оригинал профиля, иначе индекс в _upscalerCycle.
	std::vector<EffectOption> _originalFirst;
	std::vector<std::string> _upscalerCycle;
	int _cyclePos = -2;
	// На старте показа нужно один раз применить сохранённый апскейлер, когда сессия
	// действительно перейдёт в Scaling (до этого цепь ещё не готова)
	bool _pendingUpscaler = false;
	// Контекстное меню открыто: хуки пропускают ввод ему (иначе стрелки листали бы страницы)
	bool _menuOpen = false;
	// Номер запуска показа: диалог, переживший остановку и новый запуск, не должен
	// применять старые значения к новой сессии
	uint32_t _runSerial = 0;
	// Окно настроек/ввода страницы открыто или уже поставлено в очередь: хуки
	// пропускают ввод, досчёт и автолистание приостановлены, OpenFile отложен
	bool _settingsOpen = false;
	bool _settingsOpenRequested = false;
	HWND _settingsDialog = nullptr;
	// Кто был на переднем плане при запуске: активируем показ, только если не сменился
	HWND _foregroundAtStart = nullptr;
	std::optional<std::wstring> _pendingOpenFile;
	// Наведение на счётчик: подсветка и открытие ввода страницы по клику;
	// таймер наведения создаётся на старте показа
	winrt::DispatcherQueueTimer _hoverTimer{ nullptr };
	bool _hoverActive = false;
	bool _hoverHighlighted = false;
	// Скрытая API-сессия (локальный сервер апскейла): окна не показываются,
	// ввод не перехватывается, сессия не сохраняется и не останавливается пользователем
	bool _apiSession = false;
	bool _apiFailing = false;
	SIZE _apiBox{};
	std::shared_ptr<ApiUpscaleRequest> _apiCurrent;
	winrt::DispatcherQueueTimer _apiTimer{ nullptr };
	Event<GalleryStartFailure>::EventRevoker _apiFailureRevoker;
	int _apiPhase = 0;
	bool _apiVariantApplied = false;
	bool _apiQueryInFlight = false;
	std::shared_ptr<std::promise<int>> _apiQueryPromise;
	std::future<int> _apiQueryFuture;
	std::chrono::steady_clock::time_point _apiDeadline{};
	std::chrono::steady_clock::time_point _apiIdleDeadline{};
	std::filesystem::path _apiSaveFile;
	uint64_t _apiLastSaveSize = 0;
	int _apiStableTicks = 0;

	// Диагностика кучи: кольцо крошек, событие «была операция», поток проверок,
	// обработчики исключений. Всё работает только при включённой настройке.
	std::array<Breadcrumb, BREADCRUMB_COUNT> _breadcrumbs{};
	std::atomic<uint32_t> _breadcrumbNext{ 0 };
	std::atomic<bool> _heapChecksEnabled{ false };
	wil::unique_event_nothrow _diagnosticWake;
	std::jthread _heapCheckThread;
	void* _vectoredHandler = nullptr;
	LPTOP_LEVEL_EXCEPTION_FILTER _previousUnhandledFilter = nullptr;

	wil::unique_hhook _keyboardHook;
	wil::unique_hhook _mouseHook;
	winrt::DispatcherQueueTimer _autoTimer{ nullptr };
	// Строка состояния ждёт окна вывода: до него место и процент считать не от чего
	winrt::DispatcherQueueTimer _statusRetryTimer{ nullptr };
	Event<bool>::EventRevoker _scalingChangedRevoker;
};

}
