#include "pch.h"
#include "App.h"
#include "AppSettings.h"
#include "ClipboardImage.h"
#include "GalleryApiServer.h"
#include "CommonSharedConstants.h"
#include "EffectsService.h"
#include "GalleryService.h"
#include "Logger.h"
#include "NvidiaVfxParameters.h"
#include "PhotoBudget.h"
#include "PhotoFileCheck.h"
#include "PhotoPageId.h"
#include "ScalingService.h"
#include "StrHelper.h"
#include "ToastService.h"
#include "Win32Helper.h"
#include <chrono>
#include <cmath>
#include <cwctype>
#include <dwmapi.h>
#include <optional>
#include <shellapi.h>
#include <stop_token>
#include <shlobj_core.h>
#include <shobjidl_core.h>
#include <unordered_set>
#include <wincodec.h>

using namespace winrt;
using namespace winrt::GMagpie::implementation;

namespace fs = std::filesystem;

namespace GMagpie {

// Строки интерфейса галереи — из ресурсов, как весь остальной UI (все четыре
// поддерживаемые локали). Вызывается только с UI-потока.
static std::wstring _ResourceString(const wchar_t* key) {
	return std::wstring{
		ResourceLoader::GetForViewIndependentUse(CommonSharedConstants::APP_RESOURCE_MAP_ID)
			.GetString(key)
	};
}

// Временный файл картинки из буфера обмена (Ctrl+V): cache\clipboard рядом с exe.
// Pid в имени защищает файлы параллельных сборок; чистка: свой pid — всегда, чужой —
// если процесс мёртв или файл старше 7 дней (мусор после аварийных выходов).
static bool ClipboardPidAlive(uint32_t pid) noexcept {
	if (pid == 0) return false;
	wil::unique_handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
	if (!process) {
		// Нет такого процесса; ошибку доступа считаем «жив» — чужой файл не трогаем
		return GetLastError() != ERROR_INVALID_PARAMETER;
	}
	DWORD exitCode = 0;
	if (!GetExitCodeProcess(process.get(), &exitCode)) return true;
	return exitCode == STILL_ACTIVE;
}

static void CleanupClipboardTempFiles(const fs::path& dir) {
	std::error_code ec;
	fs::create_directories(dir, ec);
	if (ec) return;
	const uint32_t ownPid = GetCurrentProcessId();
	std::vector<fs::path> stale;
	for (const auto& entry : fs::directory_iterator(dir, ec)) {
		if (ec) break;
		const std::wstring name = entry.path().filename().wstring();
		if (!name.starts_with(L"clipboard-")) continue;
		const size_t pidEnd = name.find(L'-', 10);
		uint32_t pid = 0;
		if (pidEnd != std::wstring::npos) {
			try {
				pid = static_cast<uint32_t>(std::stoul(name.substr(10, pidEnd - 10)));
			} catch (...) {
				pid = 0;
			}
		}
		bool remove = pid == ownPid || pid == 0;
		if (!remove && !ClipboardPidAlive(pid)) remove = true;
		if (!remove) {
			std::error_code timeEc;
			const auto written = entry.last_write_time(timeEc);
			if (!timeEc && written < fs::file_time_type::clock::now() - std::chrono::days(7)) {
				remove = true;
			}
		}
		if (remove) stale.push_back(entry.path());
	}
	for (const fs::path& path : stale) {
		fs::remove(path, ec);
	}
}

// Большой альбом: сколько фото собирает начальная пачка до показа и сколько
// путей UI сливает за тик; сколько ждём первую пачку и как часто обновляем прогресс.
constexpr size_t INITIAL_SCAN_MAX = 256;
constexpr size_t MERGE_BUDGET = 2000;
constexpr auto INITIAL_SCAN_BUDGET = std::chrono::milliseconds(1500);
// Тик частый: каждый срез обхода короткий, между ними диспетчер успевает
// обработать сообщения интерфейса. 15 мс при срезе 10 мс - обход идёт на ~2/3
// времени, а не тысяча колбэков в секунду.
constexpr auto MERGE_TICK = std::chrono::milliseconds(15);
// Сколько времени за один тик тратим на обход: интерфейс не ждёт весь альбом
constexpr auto WALK_SLICE = std::chrono::milliseconds(10);
// Проба папки в меню перехода: короткая, чтобы UI не стоял дольше. Если не успели -
// честный тост «не удалось быстро обойти», повтор с тем же бюджетом не поможет.
constexpr auto SWITCH_SCAN_BUDGET = std::chrono::milliseconds(700);
// Как часто показывать прогресс досчёта (слишком частые обновления дёргают XAML)
constexpr uint32_t MERGE_PROGRESS_MS = 250;
// Наведение на счётчик: сколько ждать до подсветки
constexpr auto HOVER_DELAY = std::chrono::milliseconds(300);
// Ожидание апскейла перед автопереходом: опрос раз в 100 мс, без таймаута -
// раз в 50 опросов (5 с) пишем в лог, что всё ещё ждём
constexpr auto UPSCALE_POLL = std::chrono::milliseconds(100);
constexpr uint32_t UPSCALE_WAIT_LOG_TICKS = 50;
// Предел ожидания апскейла ТЕКУЩЕЙ страницы перед подготовкой следующей: 50 опросов = 5 с.
constexpr uint32_t MAX_START_WAIT_TICKS = 50;
// Предел ожидания подготовленной следующей страницы: 150 опросов = 15 с, затем пропуск
// (страница не показывается: коммит только по готовности).
constexpr uint32_t MAX_PENDING_WAIT_TICKS = 150;

// Фоновый обход альбома: итератор живёт на UI-потоке и продвигается по тикам
// таймера слияния небольшими порциями по времени - отдельный поток не нужен,
// интерфейс не блокируется бюджетом одного тика.
struct GalleryService::PlaylistScan {
	std::optional<fs::recursive_directory_iterator> iterator;
	bool done = false;
};

// Поддерживаемые растровые форматы; HEIC/AVIF доступны, если в системе стоят
// соответствующие декодеры WIC/WinRT
static const std::unordered_set<std::wstring> SUPPORTED_EXTENSIONS = {
	L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".bmp",
	L".gif", L".tif", L".tiff", L".webp", L".heic", L".heif", L".avif"
};

bool IsSupportedPhoto(std::wstring_view path) {
	std::wstring ext = fs::path(path).extension().wstring();
	std::ranges::transform(ext, ext.begin(), [](wchar_t c) { return (wchar_t)std::towlower(c); });
	return SUPPORTED_EXTENSIONS.contains(ext);
}

// Цикл апскейлеров для Num6: HLSL-ресемплеры без сторонних SDK плюс RTX VSR
// (по явной просьбе пользователя). VSR — нативный эффект: он участвует только в
// сборках с включённым RTX Video (MP_ENABLE_RTX_VIDEO_DENOISE), иначе выбор убивал
// сессию на инициализации рендерера. Остальные проверяются на доступность при
// запуске галереи (GetEffect + CanScale); отсутствующий — пропускается с логом.
// В меню остались только ACNet (нейросетевой апскейлер, единственный конкурент VSR),
// Anime4K GAN x3 L (аниме и линейные рисунки) и VSR; прочие
// ресемплеры (Lanczos, Jinc, NIS) скрыты по просьбе пользователя. Оригинал профиля - всегда первая строка.
// Не эффект, а сочетание: RTX VSR в режиме Deblur (тот же размер, снимает мыло) и затем обычный RTX VSR.
// На мыльных фото и анимациях один VSR почти не отличается от простого увеличения
static constexpr std::string_view VSR_DEBLUR_ID = "RTXVideo\\RTXVideo_VSR+Deblur";

static const std::vector<std::string> UPSCALER_CANDIDATES = {
	"ACNet"
	, std::string(ANIME4K_GAN_X3_ID)
#ifdef MP_ENABLE_RTX_VIDEO_DENOISE
	, std::string(NVIDIA_VFX_VSR_ID)
	, std::string(VSR_DEBLUR_ID)
#endif
	// Последний вариант - «совсем всё плохо»: пиксельное растяжение без модели
	, "Nearest"
};

// Человекочитаемое имя апскейлера для списка и тоста: id эффектов вида
// «Папка\\Имя» показываем без папки, у VSR — принятое короткое имя «RTX VSR».
// В конфигурацию и сравнения уходит по-прежнему полный id.
static std::wstring UpscalerDisplayName(const std::string& name) {
	// Брендовые короткие имена: полное имя каталога («Anime4K Upscale GAN x3 L»)
	// не помещается в меню, а переводить название продукта нечего
	if (name == ANIME4K_GAN_X3_ID) {
		return L"Anime4K GAN x3 L";
	}
	std::string shown = name;
	if (const auto sep = shown.rfind('\\'); sep != std::string::npos) {
		shown = shown.substr(sep + 1);
	}
	if (shown == "RTXVideo_VSR") {
		shown = "RTX VSR";
	} else if (shown == "RTXVideo_VSR+Deblur") {
		shown = "RTX VSR + Deblur";
	} else if (shown == "Nearest") {
		// Обычное слово, а не бренд - переводится
		return _ResourceString(L"Gallery_Upscaler_Pixelated");
	}
	return StrHelper::UTF8ToUTF16(shown);
}

// Оверлеи показа (строка состояния, список апскейлера) живут в topmost-полосе, но
// окно вывода при каждом показе страницы заново подтверждает свой z-порядок
// (журнал: «foreground-change», «step=first-display status=applied») — и оверлей тихо
// проваливается под фото: скриншот-прогон показывал кадр без списка и без счётчика.
// Тост GMagpie держится над фото именно потому, что topmost; layered-окно тонуло под
// DComp-владельцем даже с верным owner (проверено зондом z-порядка), поэтому окна
// обычные, owned и с таймером-страховкой (200 мс): цепочка GW_HWNDPREV проверяет,
// не оказалась ли она под окном вывода, и возвращает окно на вершину полосы.
// GetWindow-цепочка — дешёвая операция; окно вывода ищется FindWindowW'ом.
static bool IsBelowOutputWindow(HWND hwnd) noexcept {
	HWND output = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME);
	if (!output || output == hwnd) {
		return false;
	}
	for (int hops = 0; hops < 4096; ++hops) {
		hwnd = GetWindow(hwnd, GW_HWNDPREV);
		if (!hwnd) {
			return false;
		}
		if (hwnd == output) {
			return true;
		}
	}
	return false;
}

constexpr UINT_PTR Z_REASSERT_TIMER = 1;
// Постоянная строка информации о показе: номер фото, всего файлов и процент
// масштабирования (100% — родной размер). Отдельное мини-окно поверх кадра:
// topmost, click-through, не видно в Alt+Tab. Кадр отрисовывается на GPU и
// own-текст поверх него не нарисовать, поэтому окно app-side; внутри всё GDI,
// так как это ровно одна строка текста. Доступ только с UI-потока.
// EXIF-ориентация 5..8 означает «кадр сохранён повёрнутым»: исход в эффект-цепь
// идёт уже повёрнутым (источник декодирует с RespectExifOrientation), значит для
// отображения ширина и высота меняются местами. Иначе проценты на вертикальном
// телефонном снимке переворачиваются (вместо «уменьшить» показывают «увеличить»).
// Чистая функция — проверяется CPU-тестом.
static bool PhotoAppliesExifRotation(unsigned short orientation) noexcept {
	return orientation >= 5 && orientation <= 8;
}

namespace gallery_status {

constexpr const wchar_t* CLASS_NAME = CommonSharedConstants::GALLERY_STATUS_WINDOW_CLASS_NAME;

constexpr int PADDING_X = 16;
constexpr int PADDING_Y = 10;
constexpr int MARGIN = 24;          // отступ от угла кадра
constexpr COLORREF BG_COLOR = RGB(16, 16, 16);
constexpr COLORREF FG_COLOR = RGB(240, 240, 240);

// Процент окрашен по состоянию апскейла показанной страницы: красный - ещё не применён (виден оригинал),
// зелёный - применён; апскейл не нужен (фото не меньше экрана) - обычный цвет
constexpr COLORREF PENDING_COLOR = RGB(255, 99, 71);
constexpr COLORREF APPLIED_COLOR = RGB(108, 203, 95);

std::wstring g_text;
int g_textW = 0;
int g_textH = 0;
WPARAM g_upscaleState = CommonSharedConstants::PHOTO_UPSCALE_NOT_NEEDED;
// К какой странице относится состояние выше (PhotoPageIdOf; 0 - ещё неизвестно)
uint64_t g_upscalePage = 0;
// Идёт подготовка следующей страницы: состояние обновляется, но не перерисовывается
bool g_hold = false;
// Подсветка счётчика под наведением (правка номера страницы включена)
bool g_highlight = false;
wil::unique_hwnd g_hwnd;
wil::unique_hfont g_font;

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	switch (msg) {
	case WM_PAINT:
	{
		PAINTSTRUCT ps;
		HDC hdc = BeginPaint(hWnd, &ps);
		RECT rc;
		GetClientRect(hWnd, &rc);
		static const wil::unique_hbrush background{ CreateSolidBrush(BG_COLOR) };
		FillRect(hdc, &rc, background.get());
		if (g_font && !g_text.empty()) {
			SetBkMode(hdc, TRANSPARENT);
			const auto oldFont = SelectObject(hdc, g_font.get());
			// NODRAWTEXT в Common.Post.props — центрируем вручную размерами из замера
			const int x = (rc.right - rc.left - g_textW) / 2;
			const int y = (rc.bottom - rc.top - g_textH) / 2;
			// Процент - после последнего «·»; до него обычным цветом, его - цветом состояния
			const size_t split = g_text.find_last_of(L'\x00B7');
			const size_t percentAt = split == std::wstring::npos ? g_text.size() : split + 1;
			SetTextColor(hdc, FG_COLOR);
			TextOutW(hdc, x, y, g_text.c_str(), static_cast<int>(percentAt));
			SIZE prefix{};
			GetTextExtentPoint32W(hdc, g_text.c_str(), static_cast<int>(percentAt), &prefix);
			SetTextColor(hdc, g_upscaleState == CommonSharedConstants::PHOTO_UPSCALE_PENDING ? PENDING_COLOR
				: g_upscaleState == CommonSharedConstants::PHOTO_UPSCALE_APPLIED ? APPLIED_COLOR : FG_COLOR);
			TextOutW(hdc, x + prefix.cx, y, g_text.c_str() + percentAt,
				static_cast<int>(g_text.size() - percentAt));
			SelectObject(hdc, oldFont);
		}
		if (g_highlight) {
			// Наведение на счётчик: рамка акцентным цветом, пока курсор над окном
			const int dpi = GetDpiForWindow(hWnd);
			HPEN pen = CreatePen(PS_SOLID, MulDiv(2, dpi, 96), RGB(0, 120, 215));
			if (pen) {
				const auto oldPen = SelectObject(hdc, pen);
				const auto oldBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
				Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
				SelectObject(hdc, oldBrush);
				SelectObject(hdc, oldPen);
				DeleteObject(pen);
			}
		}
		EndPaint(hWnd, &ps);
		return 0;
	}
	case CommonSharedConstants::WM_GALLERY_UPSCALE_STATE:
	{
		// Обновляем тег при изменении ЛЮБОГО из двух: APPLIED A -> APPLIED B тоже
		// должна обновить страницу, иначе ожидание решит, что B ещё не готова
		const uint64_t page = static_cast<uint64_t>(lParam);
		if (g_upscaleState != wParam || g_upscalePage != page) {
			g_upscaleState = wParam;
			g_upscalePage = page;
			// При удержании текст счётчика ещё старый - цвет не перерисовываем
			if (!g_hold) {
				InvalidateRect(hWnd, nullptr, FALSE);
			}
		}
		return 0;
	}
	case WM_TIMER:
		// Страховка z-порядка: если окно вывода перетянул на себя кадр, вернуться
		if (IsBelowOutputWindow(hWnd)) {
			Logger::Get().Info("Галерея: z-страховка вернула окно показа над кадром");
			SetWindowPos(hWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
		return 0;
	case WM_NCHITTEST:
		return HTTRANSPARENT;
	}
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// Путь к фото -> пиксельный размер. Только заголовок (WIC DecodeMetadataCacheOnDemand),
// полного декодирования нет
bool TryGetImageSize(const std::wstring& path, UINT& width, UINT& height) {
	com_ptr<IWICImagingFactory> wic = try_create_instance<IWICImagingFactory>(CLSID_WICImagingFactory);
	if (!wic) {
		return false;
	}
	com_ptr<IWICBitmapDecoder> decoder;
	if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
		WICDecodeMetadataCacheOnDemand, decoder.put()))) {
		return false;
	}
	com_ptr<IWICBitmapFrameDecode> frame;
	if (FAILED(decoder->GetFrame(0, frame.put()))) {
		return false;
	}
	UINT w = 0;
	UINT h = 0;
	if (FAILED(frame->GetSize(&w, &h)) || !w || !h) {
		return false;
	}
	// GetSize возвращает размер закодированного потока БЕЗ EXIF-поворота, а на
	// экран кадр уходит повёрнутым — приведём проценты к отображаемому аспекту
	unsigned short orientation = 0;
	if (com_ptr<IWICMetadataQueryReader> reader;
		SUCCEEDED(frame->GetMetadataQueryReader(reader.put()))) {
		PROPVARIANT value{};
		if (SUCCEEDED(reader->GetMetadataByName(L"System.Photo.Orientation", &value))
			&& value.vt == VT_UI2) {
			orientation = value.uiVal;
		}
		PropVariantClear(&value);
	}
	if (PhotoAppliesExifRotation(orientation)) {
		std::swap(w, h);
	}
	width = w;
	height = h;
	return true;
}

void Update(const std::wstring& text, const RECT& frameRect) {
	g_text = text;
	// Текст сменился (перелистывание во время наведения): старая подсветка не висит
	g_highlight = false;

	static std::once_flag s_classOnce;
	std::call_once(s_classOnce, [] {
		WNDCLASSEXW wc{ .cbSize = sizeof(wc) };
		wc.lpfnWndProc = WndProc;
		wc.hInstance = GetModuleHandle(nullptr);
		wc.lpszClassName = CLASS_NAME;
		if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
			Logger::Get().Win32Error("Регистрация класса окна состояния не удалась");
		}
	});

	// Холостой owner вредит: окно вывода живёт в topmost-полосе и при каждом показе
	// страницы перетверждает свой z-порядок (WM_WINDOWPOSCHANGING в ScalingWindow),
	// а owned-оверлей OS возвращает к владельцу — ровно под кадр, каким бы topmost он
	// ни был (замерено: таймер крутил TOPMOST, окно стояло слотом ниже вывода; так же
	// падает под кадр и тост после первой же страницы). Поэтому окно без владельца:
	// держится над кадром topmost-полосой и таймером-страховкой, а без WS_EX_LAYERED —
	// layered тонул под DComp-представлением даже без владельца. Фон непрозрачный.
	if (!g_hwnd) {
		g_hwnd.reset(CreateWindowExW(
			WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
			CLASS_NAME, L"", WS_POPUP,
			0, 0, 0, 0, nullptr, nullptr, GetModuleHandle(nullptr), nullptr));
		if (!g_hwnd) {
			Logger::Get().Win32Error("Создание окна состояния галереи не удалось");
			return;
		}
	}

	if (!g_font) {
		// кегль фиксированный в DIP, растёт по dpi окна
		const int fontDpi = GetDpiForWindow(g_hwnd.get());
		g_font.reset(CreateFontW(-MulDiv(13, fontDpi, 96), 0, 0, 0, FW_SEMIBOLD,
			FALSE, FALSE, FALSE,
			DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI"));
	}

	const int dpi = GetDpiForWindow(g_hwnd.get());

	// GetDC(nullptr) освобождается только через ReleaseDC — не обёрткой DeleteDC
	HDC hdc = GetDC(nullptr);
	HGDIOBJ oldFont = g_font ? SelectObject(hdc, g_font.get()) : nullptr;
	SIZE sz{};
	if (GetTextExtentPoint32W(hdc, g_text.c_str(), static_cast<int>(g_text.size()), &sz)) {
		g_textW = sz.cx;
		g_textH = sz.cy;
	}
	if (oldFont) {
		SelectObject(hdc, oldFont);
	}
	ReleaseDC(nullptr, hdc);

	const int w = g_textW + 2 * PADDING_X * dpi / 96;
	const int h = g_textH + 2 * PADDING_Y * dpi / 96;
	const int margin = MARGIN * dpi / 96;
	// правый нижний угол кадра с отступом
	const int x = frameRect.right - margin - w;
	const int y = frameRect.bottom - margin - h;

	// Вершина topmost-полосы: см. IsBelowOutputWindow — окно вывода регулярно
	// подтверждает свой z-порядок, оверлей обязан быть выше полосы этого окна.
	if (!SetWindowPos(g_hwnd.get(), HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE)) {
		Logger::Get().Win32Error("Размещение окна состояния галереи не удалось");
		return;
	}
	Logger::Get().Info(fmt::format(
		"Галерея: окно состояния размещено, topmost={}, окно=0x{:X}",
		(GetWindowLongPtrW(g_hwnd.get(), GWL_EXSTYLE) & WS_EX_TOPMOST) != 0,
		reinterpret_cast<uintptr_t>(g_hwnd.get())));
	ShowWindow(g_hwnd.get(), SW_SHOWNOACTIVATE);
	SetTimer(g_hwnd.get(), Z_REASSERT_TIMER, 200, nullptr); // см. IsBelowOutputWindow
	InvalidateRect(g_hwnd.get(), nullptr, FALSE);
}

void Hide() noexcept {
	g_hwnd.reset();
	g_font.reset();
	g_text.clear();
	g_highlight = false;
	// Новый показ того же файла не должен увидеть старое APPLIED
	g_upscaleState = CommonSharedConstants::PHOTO_UPSCALE_NOT_NEEDED;
	g_upscalePage = 0;
	g_hold = false;
}

void SetHighlight(bool highlight) {
	if (g_highlight == highlight) return;
	g_highlight = highlight;
	if (g_hwnd) {
		InvalidateRect(g_hwnd.get(), nullptr, FALSE);
	}
}

bool IsVisible() noexcept {
	return g_hwnd && IsWindowVisible(g_hwnd.get());
}

bool GetScreenRect(RECT& rect) noexcept {
	return g_hwnd && IsWindowVisible(g_hwnd.get()) && GetWindowRect(g_hwnd.get(), &rect);
}

// Апскейл именно этой страницы уже на экране (или не нужен)? Состояние без тега
// страницы считаем неизвестным: ждать безопаснее, чем переключить раньше времени.
bool IsUpscaleReady(uint64_t page) noexcept {
	if (page == 0 || g_upscalePage != page) return false;
	return g_upscaleState == CommonSharedConstants::PHOTO_UPSCALE_APPLIED ||
		g_upscaleState == CommonSharedConstants::PHOTO_UPSCALE_NOT_NEEDED;
}

// Подготовка следующей страницы: не перерисовывать цвет, когда состояние сменится
void SetHold(bool hold) noexcept {
	g_hold = hold;
	if (!hold && g_hwnd) {
		InvalidateRect(g_hwnd.get(), nullptr, FALSE);
	}
}

} // namespace gallery_status

// Контекстное меню галереи (правая кнопка мыши и Num6) - обычное системное меню: мышь и клавиатура
// работают штатно. Оно модальное, поэтому открывается из очереди диспетчера, не из LL-хука.
// Пока меню открыто, хуки галереи пропускают ввод мимо (_menuOpen).
namespace gallery_menu {

constexpr UINT ID_UPSCALER_BASE = 1000;  // + строка списка (0 - оригинал профиля)
// Конец диапазона апскейлеров: явная граница, не зависящая от имени соседнего пункта
constexpr UINT ID_UPSCALER_END = 2000;
constexpr UINT ID_SETTINGS = 2001;
constexpr UINT ID_DELETE = 2002;
constexpr UINT ID_STOP = 2003;
constexpr UINT ID_SAVE_AS = 2004;
constexpr UINT ID_FAVORITE = 2005;
constexpr UINT ID_COPY_UPSCALED = 2006;
constexpr UINT ID_COPY_ORIGINAL = 2007;
// Подменю соседних папок: отдельный диапазон, не пересекается с апскейлерами
constexpr UINT ID_FOLDER_BASE = 3000;
constexpr UINT ID_FOLDER_END = 4000;

} // namespace gallery_menu

// Плейлист альбома: все поддерживаемые растровые файлы рекурсивно, в стабильном
// порядке по полному пути; регистр расширения не важен. Порядок — это то, что
// пользователь видит как «номера страниц», поэтому он обязан быть детерминированным.
static std::vector<std::wstring> BuildPhotoPlaylist(const std::wstring& folder, bool recursive = true) {
	std::vector<std::wstring> playlist;
	std::error_code ec;
	const auto options = fs::directory_options::skip_permission_denied;
	const auto collect = [&](auto it) {
		for (const auto& entry : it) {
			std::error_code ignore;
			if (!entry.is_regular_file(ignore) || ignore) continue;
			if (!IsSupportedPhoto(entry.path().native())) continue;
			playlist.push_back(entry.path().wstring());
		}
	};
	if (recursive) {
		fs::recursive_directory_iterator it(folder, options, ec);
		if (!ec) collect(it);
	} else {
		fs::directory_iterator it(folder, options, ec);
		if (!ec) collect(it);
	}
	if (ec) {
		Logger::Get().Error(fmt::format("Галерея: не удалось открыть папку ({})", StrHelper::UTF16ToUTF8(folder)));
		return playlist;
	}
	std::ranges::sort(playlist);
	return playlist;
}

// Системные каталоги, в которые обход альбома не заходит: корзина и служебные
// данные тома. Корень, открытый пользователем напрямую, не фильтруется - проверка
// только для записей внутри обхода.
static bool IsSystemPhotoFolderName(std::wstring_view name) noexcept {
	return name == L"$RECYCLE.BIN" || name == L"System Volume Information";
}

// Каталог, в который обход не заходит: системный по имени или атрибуту.
// Применяется только к записям внутри обхода - корень не проверяется.
static bool IsSkippedPhotoFolder(const fs::directory_entry& entry) {
	std::error_code ignore;
	if (!entry.is_directory(ignore) || ignore) return false;
	if (IsSystemPhotoFolderName(entry.path().filename().native())) return true;
	const DWORD attributes = GetFileAttributesW(entry.path().c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_SYSTEM);
}

// Папки-соседи текущего альбома для быстрого меню: дети родителя текущей папки,
// без системного мусора, по имени без учёта регистра. Текущая гарантированно в
// списке (при усечении - последней). Ходит в файловую систему: тест на временном
// каталоге.
static std::vector<std::wstring> ListSiblingFolders(std::wstring_view current, size_t maxCount) {
	std::vector<std::wstring> folders;
	if (current.empty() || maxCount == 0) return folders;
	const fs::path currentPathRaw{ current };
	std::error_code ec;
	// Одна нормализация текущей (короткое 8.3-имя, завершающий слэш): сравнение и
	// подпись пункта идут уже по ней. canonical - один запрос к ФС, не на каждый каталог.
	fs::path currentPath = fs::canonical(currentPathRaw, ec);
	if (ec) {
		ec.clear();
		currentPath = currentPathRaw.lexically_normal();
	}
	std::wstring currentText = currentPath.wstring();
	const size_t rootLength = currentPath.root_path().wstring().size();
	while (currentText.size() > rootLength &&
		(currentText.back() == L'\\' || currentText.back() == L'/')) {
		currentText.pop_back();
	}
	currentPath = fs::path(currentText);
	const fs::path parent = currentPath.parent_path();
	// У корня диска родитель - он сам: соседей нет
	if (parent.empty() || parent == currentPath) return folders;
	if (!fs::is_directory(parent, ec) || ec) return folders;

	for (fs::directory_iterator it(parent, fs::directory_options::skip_permission_denied, ec), end;
		!ec && it != end; it.increment(ec)) {
		const fs::directory_entry& entry = *it;
		std::error_code ignore;
		if (!entry.is_directory(ignore) || ignore) continue;
		if (IsSkippedPhotoFolder(entry)) continue;
		folders.push_back(entry.path().wstring());
	}
	std::ranges::sort(folders, [](const std::wstring& a, const std::wstring& b) {
		return _wcsicmp(a.c_str(), b.c_str()) < 0;
	});
	// Сначала по имени без учёта регистра (обычный случай, без обращений к ФС),
	// и только для кандидатов с тем же именем папки - equivalent (короткие имена,
	// слэши). На родителе с тысячами подкаталогов это единицы запросов к диску.
	const auto sameName = [&](const std::wstring& path) {
		return _wcsicmp(path.c_str(), currentPath.c_str()) == 0;
	};
	auto currentIt = std::ranges::find_if(folders, sameName);
	if (currentIt == folders.end()) {
		const std::wstring currentName = currentPath.filename().wstring();
		for (auto it = folders.begin(); it != folders.end(); ++it) {
			if (_wcsicmp(fs::path(*it).filename().c_str(), currentName.c_str()) != 0) {
				continue;
			}
			std::error_code eqEc;
			if (fs::equivalent(*it, currentPath, eqEc) && !eqEc) {
				currentIt = it;
				break;
			}
		}
	}
	if (currentIt != folders.end()) {
		// При усечении текущая обязана остаться (пользователь просил «с выделенной текущей»)
		if (static_cast<size_t>(currentIt - folders.begin()) >= maxCount) {
			std::swap(*currentIt, folders[maxCount - 1]);
		}
	} else if (folders.size() < maxCount) {
		folders.push_back(currentPath.wstring());
	} else {
		folders.back() = currentPath.wstring();
	}
	if (folders.size() > maxCount) {
		folders.resize(maxCount);
	}
	return folders;
}

// Общий обход альбома (начальная пачка и фоновый досчёт): фильтр системных
// каталогов, поддерживаемые расширения, порядок файловой системы. shouldStop()
// вызывается перед каждой записью; onFile(path) - для каждого найденного фото.
// true - дерево обойдено до конца, false - остановились по shouldStop или была ошибка.
template <typename ShouldStopFn, typename OnFileFn>
static bool WalkPhotoTree(const std::wstring& folder, bool recursive,
	ShouldStopFn&& shouldStop, OnFileFn&& onFile) {
	std::error_code ec;
	const auto options = fs::directory_options::skip_permission_denied;
	bool complete = true;

	const auto visitFile = [&](const fs::directory_entry& entry) {
		std::error_code ignore;
		if (!entry.is_regular_file(ignore) || ignore) return;
		if (!IsSupportedPhoto(entry.path().native())) return;
		onFile(entry.path().wstring());
	};

	try {
		if (recursive) {
			fs::recursive_directory_iterator it(folder, options, ec), end;
			if (ec) return false;
			for (; it != end; ++it) {
				if (shouldStop()) { complete = false; break; }
				if (IsSkippedPhotoFolder(*it)) {
					it.disable_recursion_pending();
					continue;
				}
				visitFile(*it);
			}
		} else {
			fs::directory_iterator it(folder, options, ec), end;
			if (ec) return false;
			for (; it != end; ++it) {
				if (shouldStop()) { complete = false; break; }
				visitFile(*it);
			}
		}
	} catch (const fs::filesystem_error&) {
		Logger::Get().Error(fmt::format("Галерея: ошибка обхода папки ({})", StrHelper::UTF16ToUTF8(folder)));
		complete = false;
	}
	return complete;
}

struct PhotoBatch {
	std::vector<std::wstring> files;
	// Дерево обойдено до конца: фоновый досчёт не нужен
	bool complete = false;
};

// Начальная пачка: не больше maxCount фото, пока не истёк дедлайн или не попросили
// остановиться. now() внедряется, чтобы тест мог проверить проверку дедлайна
// посреди обхода.
template <typename NowFn>
static PhotoBatch CollectPhotoBatch(const std::wstring& folder, bool recursive, size_t maxCount,
	std::chrono::steady_clock::time_point deadline, const std::stop_token& stop, NowFn&& now) {
	PhotoBatch batch;
	const bool walked = WalkPhotoTree(folder, recursive,
		[&] { return stop.stop_requested() || now() >= deadline || batch.files.size() >= maxCount; },
		[&](std::wstring path) { batch.files.push_back(std::move(path)); });
	// complete - только про обход ВСЕГО дерева: после быстрого обхода корня
	// (recursive == false) подпапки ещё не обойдены, даже если фото в корне есть
	batch.complete = recursive && walked;
	if (batch.files.size() >= maxCount) {
		batch.complete = false;
	}
	return batch;
}

// Что делать по итогам начальной пачки: 0 - изображений нет, 1 - начинать показ
// нельзя, но обход продолжается в фоне (Scanning), 2 - показывать сразу.
static int DecideStartOutcome(size_t initialFiles, bool scanComplete) noexcept {
	if (initialFiles > 0) return 2;
	return scanComplete ? 0 : 1;
}

// Сколько ещё путей можно обработать в этом тике досчёта
static size_t MergeBudget(size_t foundSoFar) noexcept {
	return foundSoFar >= MERGE_BUDGET ? 0 : MERGE_BUDGET - foundSoFar;
}

// Первый декодируемый индекс: сам start включён, дальше подряд до size-1, не
// больше maxTries проверок. nullopt - не нашли.
template <typename Predicate>
static std::optional<size_t> NextDecodableIndex(size_t start, size_t size, size_t maxTries,
	Predicate&& decodable) {
	for (size_t i = start, tries = 0; i < size && tries < maxTries; ++i, ++tries) {
		if (decodable(i)) return i;
	}
	return std::nullopt;
}

// Слить найденные обходом пути в плейлист: несуществующие пропускаются, известные
// дедуплицируются, новые дописываются в конец (старые индексы не сдвигаются).
// exists внедряется, чтобы тест не трогал диск.
template <typename ExistsFn>
static size_t MergePhotoPaths(std::vector<std::wstring>& playlist,
	std::unordered_set<std::wstring>& known, std::vector<std::wstring> paths, ExistsFn&& exists) {
	size_t added = 0;
	for (std::wstring& path : paths) {
		if (!exists(path)) continue;
		if (!known.insert(path).second) continue;
		playlist.push_back(std::move(path));
		++added;
	}
	return added;
}

// Финальная сортировка: текущая страница сохраняется по пути, индекс ремапится, а
// если страницы уже нет - клампится по границе плейлиста.
static void SortPhotoPlaylist(std::vector<std::wstring>& playlist, std::wstring_view current, size_t& index) {
	std::ranges::sort(playlist);
	if (playlist.empty()) {
		index = 0;
		return;
	}
	if (!current.empty()) {
		const auto it = std::ranges::find(playlist, std::wstring(current));
		if (it != playlist.end()) {
			index = static_cast<size_t>(it - playlist.begin());
			return;
		}
	}
	index = std::min(index, playlist.size() - 1);
}

// Куда вернуться после финальной сортировки: один раз, с клампом, только если это
// не openFile и пользователь ещё не листал. nullopt - перехода нет.
template <typename Predicate>
static std::optional<size_t> ResolveResumePage(size_t pending, size_t size, bool openFileEmpty,
	bool userNavigated, size_t maxTries, Predicate&& decodable) {
	if (!openFileEmpty || userNavigated || size == 0) return std::nullopt;
	return NextDecodableIndex(std::min(pending, size - 1), size, maxTries, decodable);
}

// Интервал автолистания - секунды с дробью. Одна нормализация на всех входах
// (CLI, главная страница, окно галереи): 0 - выключено, положительное меньше
// 0,1 поднимается до 0,1, больше 3600 - 3600; не-число и отрицательное - 0.
double NormalizeGalleryInterval(double seconds) noexcept {
	if (!std::isfinite(seconds) || seconds <= 0) return 0;
	return std::clamp(seconds, 0.1, 3600.0);
}

// Разбор интервала из текста: пробелы по краям, дробная часть через точку или
// запятую («1,5» = «1.5»). Мусор, пустое и отрицательное - nullopt.
std::optional<double> ParseGalleryInterval(std::wstring_view text) {
	while (!text.empty() && std::iswspace(text.front())) text.remove_prefix(1);
	while (!text.empty() && std::iswspace(text.back())) text.remove_suffix(1);
	if (text.empty()) return std::nullopt;

	double value = 0;
	double fractionScale = 0.1;
	bool separatorSeen = false;
	for (const wchar_t c : text) {
		if (c >= L'0' && c <= L'9') {
			if (separatorSeen) {
				value += static_cast<double>(c - L'0') * fractionScale;
				fractionScale /= 10;
			} else {
				value = value * 10 + static_cast<double>(c - L'0');
			}
		} else if ((c == L'.' || c == L',') && !separatorSeen) {
			separatorSeen = true;
		} else {
			// знак, буквы, второй разделитель
			return std::nullopt;
		}
	}
	return value;
}

// Секунды -> миллисекунды таймера: 0,3 с - ровно 300 мс (llround, а не усечение)
static std::chrono::milliseconds IntervalMilliseconds(double seconds) noexcept {
	return std::chrono::milliseconds(std::llround(seconds * 1000.0));
}

// Номер страницы из текста: только цифры, диапазон 1..total, результат с нуля.
// Пустое, 0, мусор и пустой плейлист - nullopt.
static std::optional<size_t> PhotoPageFromText(std::wstring_view text, size_t total) {
	if (total == 0) return std::nullopt;
	while (!text.empty() && std::iswspace(text.front())) text.remove_prefix(1);
	while (!text.empty() && std::iswspace(text.back())) text.remove_suffix(1);
	if (text.empty()) return std::nullopt;

	size_t value = 0;
	for (const wchar_t c : text) {
		if (c < L'0' || c > L'9') return std::nullopt;
		const size_t digit = static_cast<size_t>(c - L'0');
		if (value > (static_cast<size_t>(-1) - digit) / 10) return std::nullopt;  // переполнение
		value = value * 10 + digit;
	}
	if (value == 0) return std::nullopt;
	return std::min(value, total) - 1;
}

// Какой апскейлер включить на старте: позиция в цикле (-1 - оригинал профиля).
// saved - прошлый выбор пользователя, profileFirst - первый эффект стартовой цепи,
// profileHasVsr - есть ли VSR где угодно в этой цепи (значит VSR здесь работает).
// Приоритет авто-выбора: VSR+Deblur, VSR, ACNet, Nearest; VSR-варианты - только при
// доказанном VSR, иначе на машине без VSR показ упал бы на первом же перезапуске.
static int ChooseUpscalerIndex(const std::vector<std::string>& cycle,
	std::string_view saved, std::string_view profileFirst, bool profileHasVsr) {
	const auto find = [&](std::string_view id) -> std::optional<int> {
		if (id.empty()) return std::nullopt;
		if (id == profileFirst) return -1;
		const auto it = std::find_if(cycle.begin(), cycle.end(),
			[id](const std::string& name) { return std::string_view(name) == id; });
		if (it != cycle.end()) return static_cast<int>(it - cycle.begin());
		return std::nullopt;
	};

	if (const auto savedIndex = find(saved)) return *savedIndex;

	if (profileHasVsr) {
		for (const std::string_view id : { std::string_view(VSR_DEBLUR_ID),
			std::string_view(NVIDIA_VFX_VSR_ID) }) {
			if (const auto index = find(id)) return *index;
		}
	}
	for (const std::string_view id : { std::string_view("ACNet"), std::string_view("Nearest") }) {
		if (const auto index = find(id)) return *index;
	}
	return -1;
}

// Контекстное меню и «Открыть с помощью»: HKCU\Software\Classes, права администратора не нужны.
// Динамический пункт на каждом поддерживаемом расширении (SystemFileAssociations не трогает
// программу по умолчанию), плюс Applications\GMagpie.exe для списка «Открыть с помощью».
bool GalleryService::RegisterShell(bool enable) {
	static constexpr const wchar_t* VERB = L"GMagpie.Gallery";
	static constexpr const wchar_t* APP_KEY = L"Software\\Classes\\Applications\\GMagpie.exe";

	const std::wstring exe = Win32Helper::GetExePath().native();
	const std::wstring command = fmt::format(L"\"{}\" \"%1\"", exe);
	const std::wstring icon = fmt::format(L"\"{}\",0", exe);
	bool ok = true;
	const auto setValue = [&](const std::wstring& key, const wchar_t* name, const std::wstring& value) {
		const LSTATUS status = RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ,
			value.c_str(), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
		if (status != ERROR_SUCCESS) {
			Logger::Get().Win32Error(fmt::format("Запись в реестр не удалась ({})", StrHelper::UTF16ToUTF8(key)));
			ok = false;
		}
	};
	const auto deleteTree = [&](const std::wstring& key) {
		const LSTATUS status = RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
		if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) {
			Logger::Get().Win32Error(fmt::format("Удаление из реестра не удалось ({})", StrHelper::UTF16ToUTF8(key)));
			ok = false;
		}
	};

	if (enable) {
		const std::wstring label = _ResourceString(L"Home_Gallery_ShellMenu");
		setValue(APP_KEY, L"FriendlyAppName", L"GMagpie");
		setValue(std::wstring(APP_KEY) + L"\\shell\\open", L"MUIVerb", label);
		setValue(std::wstring(APP_KEY) + L"\\shell\\open\\command", nullptr, command);
	} else {
		deleteTree(APP_KEY);
	}
	for (const std::wstring& ext : SUPPORTED_EXTENSIONS) {
		const std::wstring verbKey = fmt::format(L"Software\\Classes\\SystemFileAssociations\\{}\\shell\\{}", ext, VERB);
		if (enable) {
			setValue(std::wstring(APP_KEY) + L"\\SupportedTypes", ext.c_str(), L"");
			setValue(verbKey, nullptr, _ResourceString(L"Home_Gallery_ShellMenu"));
			setValue(verbKey, L"Icon", icon);
			setValue(verbKey + L"\\command", nullptr, command);
		} else {
			deleteTree(verbKey);
		}
	}
	SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
	return ok;
}

bool GalleryService::IsShellRegistered() {
	const std::wstring key = fmt::format(
		L"Software\\Classes\\SystemFileAssociations\\{}\\shell\\GMagpie.Gallery\\command", *SUPPORTED_EXTENSIONS.begin());
	return RegGetValueW(HKEY_CURRENT_USER, key.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

// Приём файлов от второго запуска: message-only окно, WM_COPYDATA с путём. Обработка уходит в очередь
// диспетчера - внутри SendMessage отправителя нельзя запускать показ.
static constexpr const wchar_t* IPC_WINDOW_CLASS = L"GMagpie_GalleryIpc";
static constexpr ULONG_PTR IPC_OPEN_FILE = 0x47414C31;

static LRESULT CALLBACK GalleryIpcProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	if (msg == WM_COPYDATA) {
		const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
		if (data && data->dwData == IPC_OPEN_FILE && data->lpData && data->cbData >= sizeof(wchar_t)) {
			std::wstring file(static_cast<const wchar_t*>(data->lpData), data->cbData / sizeof(wchar_t));
			file.resize(wcsnlen(file.c_str(), file.size()));
			App::Get().Dispatcher().TryEnqueue([file = std::move(file)]() mutable {
				GalleryService::Get().OpenFile(std::move(file));
			});
			return TRUE;
		}
		return FALSE;
	}
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

void GalleryService::CreateIpcWindow() {
	const WNDCLASSEXW wc{
		.cbSize = sizeof(WNDCLASSEXW),
		.lpfnWndProc = GalleryIpcProc,
		.hInstance = GetModuleHandle(nullptr),
		.lpszClassName = IPC_WINDOW_CLASS
	};
	RegisterClassExW(&wc);
	if (!CreateWindowExW(0, IPC_WINDOW_CLASS, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr)) {
		Logger::Get().Win32Error("Окно приёма файлов галереи не создано");
	}
}

bool GalleryService::ForwardToRunning(std::wstring_view file) {
	const std::wstring path(file);
	const COPYDATASTRUCT data{
		.dwData = IPC_OPEN_FILE,
		.cbData = static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t)),
		.lpData = const_cast<wchar_t*>(path.c_str())
	};
	// Первый экземпляр мог только что стартовать и ещё не создать окно приёма
	for (int attempt = 0; attempt < 30; ++attempt) {
		if (const HWND target = FindWindowExW(HWND_MESSAGE, nullptr, IPC_WINDOW_CLASS, nullptr)) {
			DWORD_PTR result = 0;
			if (SendMessageTimeoutW(target, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data),
				SMTO_ABORTIFHUNG, 3000, &result) && result) {
				return true;
			}
			return false;
		}
		Sleep(100);
	}
	return false;
}

void GalleryService::OpenFile(std::wstring file) {
	// Открыто модальное окно галереи: запрос выполнится после его закрытия
	// (вложенный цикл иначе запустил бы новую галерею под окном)
	if (_settingsOpen) {
		_pendingOpenFile = std::move(file);
		return;
	}
	std::error_code ec;
	if (!IsSupportedPhoto(file) || !fs::is_regular_file(file, ec)) {
		Logger::Get().Warn(fmt::format("Галерея: переданный файл не открыт ({})", StrHelper::UTF16ToUTF8(file)));
		return;
	}
	std::wstring folder = fs::path(file).parent_path().wstring();
	if (_startState == StartState::Scanning) {
		// Показ ещё не открыт: отменяем скан и начинаем файл с чистого состояния
		_Cleanup();
		Start(std::move(folder), 0, -1, 0, std::move(file));
		return;
	}
	if (!_running) {
		Start(std::move(folder), 0, -1, 0, std::move(file));
		return;
	}
	// Идущий показ: тот же плейлист-«соседи по папке», что и при обычном открытии файла.
	// Досчёт старого альбома больше не нужен - его плейлист сейчас заменится.
	if (_mergeTimer) {
		_mergeTimer.Stop();
		_mergeTimer = nullptr;
	}
	_scan.reset();
	const auto playlist = BuildPhotoPlaylist(folder, false);
	const auto it = std::ranges::find_if(playlist, [&](const std::wstring& path) {
		return _wcsicmp(path.c_str(), file.c_str()) == 0;
	});
	if (it == playlist.end()) return;
	_playlist = playlist;
	_knownPaths.clear();
	_knownPaths.insert(_playlist.begin(), _playlist.end());
	_folder = std::move(folder);
	_index = static_cast<size_t>(it - playlist.begin());
	_stepDirection = 1;
	_pendingResumeIndex = 0;
	_userNavigated = true;
	_ResetAutoTimer();
	_ShowCurrent();
}

// Сохранённая страница может оказаться за пределами текущего альбома (файлы
// удалили, добавили подпапку) — восстанавливаем ближайшую существующую.
static size_t PhotoResumeIndex(size_t saved, size_t count) noexcept {
	return count == 0 ? 0 : std::min(saved, count - 1);
}

bool GalleryService::Start(std::wstring folder, double intervalSeconds, int scalingModeIdx, size_t startIndex,
	std::wstring openFile) {
	_lastStartFailure = GalleryStartFailure::Other;
	if (_startState != StartState::Idle) {
		Logger::Get().Warn("Галерея уже запущена; сначала остановите текущую сессию");
		return false;
	}

	_startScalingModeIdx = scalingModeIdx;
	// Нормализация на границе: CLI, главная страница и окно галереи подчиняются
	// одному правилу, минимум 0,1 с не обойти старым значением в конфиге
	_intervalSeconds = NormalizeGalleryInterval(intervalSeconds);
	_openFile = std::move(openFile);
	_userNavigated = false;
	_pendingResumeIndex = startIndex;
	_knownPaths.clear();

	// Копия: дальше folder переезжает в _folder, а лямбда нужна и после этого
	const std::wstring albumFolder = folder;
	const auto failNoImages = [&] {
		Logger::Get().Error(fmt::format("Галерея: в папке нет поддерживаемых изображений ({})",
			StrHelper::UTF16ToUTF8(albumFolder)));
		_lastStartFailure = GalleryStartFailure::NoImages;
		if (AppSettings::Get().GalleryLastFolder().native() == albumFolder) {
			// продолжать больше некуда: сохранённая сессия ведёт в пустую папку
			AppSettings::Get().GalleryLastSession({}, 0, 0);
		}
		return false;
	};

	if (!_openFile.empty()) {
		// Открыть одно фото: полный нерекурсивный обход папки, без фонового досчёта
		_BuildPlaylist(folder, false);
		if (_playlist.empty()) {
			return failNoImages();
		}
		// Страница - сам файл (в плейлисте тот же префикс папки, регистр имени не важен)
		const auto it = std::ranges::find_if(_playlist, [&](const std::wstring& path) {
			return _wcsicmp(path.c_str(), _openFile.c_str()) == 0;
		});
		if (it == _playlist.end()) {
			Logger::Get().Warn(fmt::format("Галерея: открываемый файл не найден в папке ({}), начинаем с первого",
				StrHelper::UTF16ToUTF8(_openFile)));
		}
		_index = it == _playlist.end() ? 0 : static_cast<size_t>(it - _playlist.begin());
		_folder = std::move(folder);
		_stepDirection = 1;
		_knownPaths.insert(_playlist.begin(), _playlist.end());
		return _StartShowFromPlaylist();
	}

	// Обычное открытие папки: сначала быстрый обход корня, затем ограниченный по
	// времени обход дерева. Полный обход никогда не блокирует интерфейс: остальное
	// дочитывается в фоне.
	const auto deadline = std::chrono::steady_clock::now() + INITIAL_SCAN_BUDGET;
	const auto now = [] { return std::chrono::steady_clock::now(); };
	const std::stop_token noStop;
	PhotoBatch batch = CollectPhotoBatch(folder, false, INITIAL_SCAN_MAX, deadline, noStop, now);
	bool needScan = true;
	if (batch.files.empty()) {
		batch = CollectPhotoBatch(folder, true, INITIAL_SCAN_MAX, deadline, noStop, now);
		needScan = !batch.complete;
	}
	// Быстрый обход корня не мог обойти подпапки, поэтому needScan остаётся true.

	std::ranges::sort(batch.files);
	_playlist = std::move(batch.files);
	_knownPaths.insert(_playlist.begin(), _playlist.end());
	_folder = std::move(folder);
	_stepDirection = 1;

	const int outcome = DecideStartOutcome(_playlist.size(), !needScan);
	if (outcome == 0) {
		return failNoImages();
	}
	if (outcome == 1) {
		// Первая пачка ещё не найдена: показ откроется, когда фон что-то найдёт
		if (!_StartBackgroundScan()) {
			_lastStartFailure = GalleryStartFailure::Other;
			_startState = StartState::Idle;
			_running = false;
			_InvokeStartFailure();
			return false;
		}
		_index = 0;
		_startState = StartState::Scanning;
		_running = true;
		Logger::Get().Info(fmt::format("Галерея: обход в фоне, показ начнётся с первой пачки ({})",
			StrHelper::UTF16ToUTF8(_folder)));
		return true;
	}

	// восстанавливать можно только на существующую страницу: альбом с прошлого
	// запуска мог измениться (файлы удалены, добавлены подпапки)
	_index = PhotoResumeIndex(startIndex, _playlist.size());
	if (startIndex >= _playlist.size()) {
		Logger::Get().Warn(fmt::format("Галерея: сохранённая страница {} недоступна ({} файлов), начинаем с {}",
			startIndex + 1, _playlist.size(), _index + 1));
	}
	if (needScan && !_StartBackgroundScan()) {
		// Досчёт - необязательная часть: показ уже найденной пачки продолжается
		Logger::Get().Warn("Галерея: фоновый досчёт не запущен");
	}
	return _StartShowFromPlaylist();
}

bool GalleryService::_StartShowFromPlaylist() {
	if (_startState == StartState::Showing) {
		return true;
	}
	if (_playlist.empty() || _index >= _playlist.size()) {
		return false;
	}

	// Первая страница могла быть нечитаемой (битый файл из системной папки или
	// сохранённая страница): проверяем до 5 кандидатов, прежде чем открывать сессию
	// на заведомо мёртвом файле. Все нечитаемы - оставляем как есть, ошибёт сессия.
	if (const auto next = NextDecodableIndex(_index, _playlist.size(), 5,
		[this](size_t i) { return IsDecodablePhotoFile(_playlist[i]); })) {
		_index = *next;
	}

	_upscalerCycle.clear();
	for (const std::string& name : UPSCALER_CANDIDATES) {
		// Достаточно, что эффект есть: CanScale значит «размер выхода свободный», а ACNet увеличивает
		// ровно вдвое - с этой проверкой он молча пропадал из списка
		const std::string_view effect = name == VSR_DEBLUR_ID ? NVIDIA_VFX_VSR_ID : std::string_view(name);
		if (EffectsService::Get().GetEffect(StrHelper::UTF8ToUTF16(effect))) {
			_upscalerCycle.push_back(name);
		} else {
			Logger::Get().Warn(fmt::format("Галерея: апскейлер недоступен, пропущен: {}", name));
		}
	}
	// Сохранённый выбор применим один раз, когда сессия перейдёт в Scaling:
	// сразу после StartPhotoSession цепь ещё не готова
	_pendingUpscaler = true;

	// Кто на переднем плане сейчас - запомним: активация показа уместна, только если
	// пользователь не переключился на другую программу за время запуска
	_foregroundAtStart = Win32Helper::GetRealForegroundWindow();
	if (!ScalingService::Get().StartPhotoSession(_playlist[_index], _startScalingModeIdx, _apiSession, _apiBox)) {
		// Обычно это «ещё идёт обычное масштабирование»: пользователю нужно
		// дождаться его конца, а не искать картинки в папке
		_lastStartFailure = ScalingService::Get().IsScaling()
			? GalleryStartFailure::SessionBusy : GalleryStartFailure::Other;
		_Cleanup();
		_InvokeStartFailure();
		return false;
	}
	_photoSessionStarted = true;

	// Сессия могла быть остановлена извне (ошибка, завершение приложения) — тогда
	// убираем хуки и таймер. При штатной остановке IsPhotoSession() уже сброшен.
	_scalingChangedRevoker = ScalingService::Get().IsScalingChanged(
		winrt::auto_revoke, [this](bool isScaling) {
			if (isScaling) {
				// Сессия поднялась: сохранённый на старте апскейлер применяем следующим
				// оборотом диспетчера - внутри этого события состояние ещё не Scaling,
				// и RestartPhotoEffects отказал бы
				App::Get().Dispatcher().TryEnqueue([] {
					auto& self = GalleryService::Get();
					self._TryApplyPendingUpscaler();
					self._OnScalingStarted();
				});
				return;
			}
			// Промежуточное false при старте (окно останавливается перед новым запуском)
			// не должно сбрасывать выбор, который ждёт первого true этой сессии
			if (ScalingService::Get().IsPhotoSession()) {
				return;
			}
			_pendingUpscaler = false;
			// Снимать подписку из её же обработчика нельзя: Invoke идёт по списку
			// делегатов, а _Cleanup рвёт этот элемент (Event.h прямо это запрещает) —
			// мог бы пропасть следующий подписчик после галереи. Делаем то же самое
			// следующим оборотом диспетчера, когда Invoke вернёт управление.
			App::Get().Dispatcher().TryEnqueue([this] {
				if (_running) {
					_Cleanup();
				}
			});
		});

	_keyboardHook.reset(SetWindowsHookExW(WH_KEYBOARD_LL, _KeyboardHookProc,
		GetModuleHandle(nullptr), 0));
	_mouseHook.reset(SetWindowsHookExW(WH_MOUSE_LL, _MouseHookProc,
		GetModuleHandle(nullptr), 0));
	if (!_keyboardHook || !_mouseHook) {
		Logger::Get().Win32Error("Установка глобальных хуков галереи не удалась");
		_lastStartFailure = GalleryStartFailure::Other;
		_Cleanup();
		ScalingService::Get().StopPhotoSession();
		_InvokeStartFailure();
		return false;
	}

	if (_intervalSeconds > 0) {
		// Ошибка создания таймера - провал старта: иначе фото-сессия и хуки висели бы
		// до следующей попытки Start
		if (!_EnsureAutoTimer()) {
			_lastStartFailure = GalleryStartFailure::Other;
			_Cleanup();
			ScalingService::Get().StopPhotoSession();
			_InvokeStartFailure();
			return false;
		}
		_autoTimer.Start();
	}

	// Правка счётчика по наведению: таймер нужен только при включённой настройке
	_EnsureHoverTimer();

	_lastStartFailure = GalleryStartFailure::None;
	_running = true;
	_startState = StartState::Showing;
	// Новый показ: открытый диалог прошлой сессии больше не имеет права применять значения
	++_runSerial;
	if (AppSettings::Get().GalleryHeapChecks()) {
		_StartHeapChecks();
	}
	// Первая страница та же, что и при листании: строка состояния и сохранённое
	// положение должны появляться сразу, а не после первого нажатия
	_UpdateStatusOverlay();
	_PersistSession(true);
	ProgressChanged.Invoke(_index + 1, _playlist.size());
	Logger::Get().Info(fmt::format("Галерея запущена: {} файлов, страница {}/{}, интервал {} c, апскейлеров в цикле: {}",
		_playlist.size(), _index + 1, _playlist.size(), _intervalSeconds, _upscalerCycle.size()));
	return true;
}

void GalleryService::_InvokeStartFailure() {
	try {
		StartFailure.Invoke(_lastStartFailure);
	} catch (...) {
		Logger::Get().Error("Подписчик StartFailure бросил исключение");
	}
	// После события: API-флаг больше не нужен подписчикам (HomeViewModel уже
	// видел активную API-сессию и промолчал), рекордер сроковки снимаем здесь
	if (_apiSession) {
		_apiSession = false;
		ScalingService::Get().SetApiErrorRecorder(nullptr);
	}
}

bool GalleryService::_StartBackgroundScan() {
	try {
		_mergeTimer = App::Get().Dispatcher().CreateTimer();
		_mergeTimer.Interval(MERGE_TICK);
		_mergeTimer.IsRepeating(true);
		_mergeTimer.Tick([this](auto const&, auto const&) { _MergeScan(); });
		_mergeTimer.Start();
	} catch (const winrt::hresult_error& e) {
		Logger::Get().ComError("Галерея: таймер досчёта не создан", e.code());
		_mergeTimer = nullptr;
		return false;
	}

	_scan = std::make_shared<PlaylistScan>();
	std::error_code ec;
	_scan->iterator.emplace(_folder, fs::directory_options::skip_permission_denied, ec);
	if (ec) {
		Logger::Get().Error(fmt::format("Галерея: фоновый обход не открыл папку ({})",
			StrHelper::UTF16ToUTF8(_folder)));
		_scan->iterator.reset();
		_scan->done = true;
	}
	return true;
}

void GalleryService::_MergeScan() {
	if (_settingsOpen) {
		// Модальное окно открыто: вложенный цикл не должен сливать пути под ним
		return;
	}
	if (!_scan || _startState == StartState::Idle) {
		return;
	}
	// Порция обхода на тик: не больше MERGE_BUDGET путей и WALK_SLICE времени -
	// остальное продолжит следующий тик, интерфейс не ждёт весь альбом
	std::vector<std::wstring> paths;
	if (_scan->iterator) {
		fs::recursive_directory_iterator& it = *_scan->iterator;
		const fs::recursive_directory_iterator end;
		const auto sliceEnd = std::chrono::steady_clock::now() + WALK_SLICE;
		std::error_code walkEc;
		while (it != end && MergeBudget(paths.size()) > 0 && std::chrono::steady_clock::now() < sliceEnd) {
			const fs::directory_entry& entry = *it;
			std::error_code ignore;
			if (entry.is_directory(ignore) && !ignore) {
				if (IsSkippedPhotoFolder(entry)) {
					it.disable_recursion_pending();
				}
			} else if (entry.is_regular_file(ignore) && !ignore && IsSupportedPhoto(entry.path().native())) {
				paths.push_back(entry.path().wstring());
			}
			it.increment(walkEc);
			if (walkEc) {
				Logger::Get().Error(fmt::format("Галерея: ошибка фонового обхода ({})",
					StrHelper::UTF16ToUTF8(_folder)));
				break;
			}
		}
		if (it == end || walkEc) {
			_scan->iterator.reset();
			_scan->done = true;
		}
	} else {
		_scan->done = true;
	}
	const bool done = _scan->done;

	const size_t added = MergePhotoPaths(_playlist, _knownPaths, std::move(paths),
		[](const std::wstring& path) {
			std::error_code ec;
			return fs::exists(path, ec) && !ec;
		});

	const bool wasScanning = _startState == StartState::Scanning;
	if (wasScanning && !_playlist.empty()) {
		// Первая пачка: открываем показ; провал уже всё очистил и сообщил сам
		if (!_StartShowFromPlaylist()) {
			return;
		}
	} else if (added && _startState == StartState::Showing) {
		if (!std::exchange(_statusUpdateQueued, true)) {
			App::Get().Dispatcher().TryEnqueue(winrt::DispatcherQueuePriority::Low, [this] {
				_statusUpdateQueued = false;
				if (_running) {
					_UpdateStatusOverlay();
				}
			});
		}
		const uint32_t tick = GetTickCount();
		if (tick - _lastMergeProgressTick >= MERGE_PROGRESS_MS) {
			_lastMergeProgressTick = tick;
			ProgressChanged.Invoke(_index + 1, _playlist.size());
		}
		_PersistSession(false);
	}

	if (done) {
		_FinishScan();
	}
}

void GalleryService::_FinishScan() {
	if (_mergeTimer) {
		_mergeTimer.Stop();
		_mergeTimer = nullptr;
	}
	_scan.reset();

	if (_startState == StartState::Scanning) {
		// За весь обход не нашли ни одного фото
		_startState = StartState::Idle;
		_running = false;
		_lastStartFailure = GalleryStartFailure::NoImages;
		if (AppSettings::Get().GalleryLastFolder().native() == _folder) {
			AppSettings::Get().GalleryLastSession({}, 0, 0);
		}
		try {
			ProgressChanged.Invoke(0, 0);
		} catch (...) {
			Logger::Get().Error("Подписчик ProgressChanged бросил исключение");
		}
		_InvokeStartFailure();
		return;
	}
	if (_startState != StartState::Showing) {
		return;
	}

	// Финальный порядок детерминирован; текущая страница сохраняется по пути.
	const std::wstring current = _index < _playlist.size() ? _playlist[_index] : std::wstring{};
	const size_t shown = _index;
	SortPhotoPlaylist(_playlist, current, _index);

	// Однократный возврат к сохранённой странице, только если пользователь не листал
	if (const auto next = ResolveResumePage(_pendingResumeIndex, _playlist.size(),
		_openFile.empty(), _userNavigated, 5,
		[this](size_t i) { return IsDecodablePhotoFile(_playlist[i]); })) {
		_index = *next;
	}
	_pendingResumeIndex = 0;

	Logger::Get().Info(fmt::format("Галерея: досчёт завершён: {} файлов, страница {}",
		_playlist.size(), _index + 1));
	if (_index != shown) {
		// _ShowCurrent сам обновляет прогресс и сохраняет позицию
		_ShowCurrent();
		// Переход к сохранённой странице - как ручная навигация: ожидание апскейла заново
		_upscaleWaitedTicks = 0;
	} else {
		_UpdateStatusOverlay();
		ProgressChanged.Invoke(_index + 1, _playlist.size());
	}
	// Итоговый размер плейлиста фиксируем принудительно
	_PersistSession(true);
}

// Продолжение прошлого просмотра: та же папка и та же страница, что были при
// последней остановке. Ошибкой считается только недоступная папка — пустой
// плейлист или недостижимая страница разбирает Start
bool GalleryService::StartLast(double intervalSeconds) {
	// Причина отказа актуальна только для текущего запуска: иначе при недоступной
	// папке главной странице показался бы тост с причиной ПРОШЛОГО отказа
	_lastStartFailure = GalleryStartFailure::Other;
	const fs::path folder = AppSettings::Get().GalleryLastFolder();
	std::error_code ec;
	if (folder.empty() || !fs::is_directory(folder, ec)) {
		Logger::Get().Warn(fmt::format("Галерея: продолжать нечего, папка прошлой сессии недоступна ({})",
			StrHelper::UTF16ToUTF8(folder.native())));
		return false;
	}

	return Start(folder.native(), intervalSeconds, -1, AppSettings::Get().GalleryLastIndex());
}

// Картинка из буфера обмена: временный файл в cache\clipboard и обычный показ
// из одного файла. Сессия не сохраняется (`_PersistSession` подавлен флагом),
// поэтому «Продолжить» после неё ведёт к прежней сессии.
bool GalleryService::StartClipboardImage() {
	if (_running || _startState != StartState::Idle) return false;
	const fs::path dir = Win32Helper::GetExePath().parent_path() /
		CommonSharedConstants::CACHE_DIR / L"clipboard";
	CleanupClipboardTempFiles(dir);
	if (!_clipboardPendingDelete.empty()) {
		std::error_code ec;
		fs::remove(_clipboardPendingDelete, ec);
		_clipboardPendingDelete.clear();
	}
	fs::path file = dir / fmt::format(L"clipboard-{}-{}-{}{}",
		GetCurrentProcessId(), GetClipboardSequenceNumber(), GetTickCount64(), ClipboardImageExtension());
	if (!SaveClipboardImageToFile(file)) {
		Logger::Get().Warn("Галерея: картинку из буфера сохранить не удалось");
		return false;
	}
	_clipboardSession = true;
	_clipboardFile = file;
	if (!Start(dir.native(), AppSettings::Get().GalleryInterval(), -1, 0, file.native())) {
		_clipboardSession = false;
		_clipboardFile.clear();
		std::error_code ec;
		fs::remove(file, ec);
		return false;
	}
	Logger::Get().Info(fmt::format("Галерея: открыта картинка из буфера ({})",
		StrHelper::UTF16ToUTF8(file.native())));
	return true;
}

int GalleryService::_MapApiUpscaler(const std::wstring& name) {
	// -1 original; >=0 индекс цикла; -2 неизвестное имя (400); -3 недоступен в этой сборке/конфиге (503)
	if (!_EnsureUpscalerSnapshot()) return -3;
	std::wstring lower = name;
	for (wchar_t& c : lower) {
		c = static_cast<wchar_t>(std::towlower(c));
	}
	if (lower == L"original") return -1;
	const auto findCycle = [this](const std::string& id) {
		for (size_t i = 0; i < _upscalerCycle.size(); ++i) {
			if (_upscalerCycle[i] == id) return static_cast<int>(i);
		}
		// Первый эффект профиля вырезан из цикла в позицию -1 (см. _EnsureUpscalerSnapshot) —
		// тот же эффект с параметрами профиля, а не «недоступен»
		if (!_originalFirst.empty() && _originalFirst[0].name == id) return -1;
		return -3;
	};
	if (lower == L"vsr-deblur" || lower == L"vsr+deblur") return findCycle(std::string(VSR_DEBLUR_ID));
	if (lower == L"vsr") return findCycle(std::string(NVIDIA_VFX_VSR_ID));
	if (lower == L"acnet") return findCycle("ACNet");
	if (lower == L"anime") return findCycle(std::string(ANIME4K_GAN_X3_ID));
	if (lower == L"pixelated" || lower == L"pixel" || lower == L"nearest") return findCycle("Nearest");
	return -2;
}

void GalleryService::_CompleteApiRequest(const std::shared_ptr<ApiUpscaleRequest>& request, bool ok, std::string error) {
	{
		std::lock_guard lock(request->mutex);
		if (request->done) return;
		request->done = true;
		request->ok = ok;
		request->error = std::move(error);
	}
	request->cv.notify_all();
}

void GalleryService::_FailApiRequest(const std::shared_ptr<ApiUpscaleRequest>& request, const std::string& error) {
	// Локальная копия обязательна: параметр может алиасить _apiCurrent,
	// который сбрасывается ниже (AbortApiUpscale) — объект не должен умереть
	// раньше финального _CompleteApiRequest
	const std::shared_ptr<ApiUpscaleRequest> keepAlive = request;
	// Отложенный teardown устаревшего запроса не трогает состояние нового
	if (_apiCurrent != request) return;
	{
		std::lock_guard lock(request->mutex);
		if (request->done) return;
	}
	if (_apiFailing) return;
	_apiFailing = true;
	if (_apiTimer) {
		_apiTimer.Stop();
		_apiTimer = nullptr;
	}
	_apiFailureRevoker.Revoke();
	ScalingService::Get().SetApiErrorRecorder(nullptr);
	_apiQueryInFlight = false;
	_apiQueryPromise = nullptr;
	_apiQueryFuture = {};
	const fs::path altSaveFile = [&] {
		fs::path alt = _apiSaveFile;
		alt.replace_extension(request->inputFile.extension());
		return alt;
	}();
	if (_running) _StopNow();
	{
		// Выходной файл мог не успеть появиться к моменту провала; в любом случае
		// чистим оба кандидата здесь, а не полагаемся на серверный scope-exit
		std::error_code ec;
		fs::remove(_apiSaveFile, ec);
		fs::remove(altSaveFile, ec);
	}
	_apiSession = false;
	_apiCurrent = nullptr;
	_apiFailing = false;
	_CompleteApiRequest(keepAlive, false, error);
}

bool GalleryService::BeginApiUpscale(std::shared_ptr<ApiUpscaleRequest> request) {
	// Обработчик уже ушёл без ответа (дисконнект/остановка/смена порта), пока задача стояла в очереди
	if (request->cancelled.load(std::memory_order_acquire)) {
		_CompleteApiRequest(request, false, "server stopping");
		return false;
	}
	// Только UI-поток (сервер ставит задачу в диспетчер)
	if (_running || _startState != StartState::Idle || _apiCurrent) {
		_CompleteApiRequest(request, false, "busy: gallery session running");
		return false;
	}
	_apiCurrent = request;
	_apiSession = true;
	_apiBox = request->box;
	// Входным файлом владеет UI-сессия (удаление после остановки фото-сессии);
	// _clipboardSession здесь не выставляем — подавление сохранения даёт _apiSession
	_clipboardFile = request->inputFile;
	_pendingUpscaler = false;
	_apiPhase = -1;
	_apiVariantApplied = false;
	_apiQueryInFlight = false;
	_apiQueryPromise = nullptr;
	_apiDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
	_apiIdleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	// Старые выходы и входы этого pid в cache\api чистят плейлист следующей сессии; убираем до старта
	{
		std::error_code ec;
		const fs::path apiDir = request->inputFile.parent_path();
		for (const auto& entry : fs::directory_iterator(apiDir, ec)) {
			const std::wstring name = entry.path().filename().wstring();
			if (name.starts_with(L"out-") ||
				(name.starts_with(L"in-") && entry.path().filename() != request->inputFile.filename())) {
				fs::remove(entry.path(), ec);
			}
		}
	}
	// Выходной файл — с отдельным префиксом out-: путь с тем же именем, что входной,
	// при NOT_NEEDED коллизит с входом (SavePhotoUpscaled меняет только расширение) и
	// машина ложно «находила» готовый файл по входному.
	_apiSaveFile = request->inputFile.parent_path() /
		fmt::format(L"out-{}-{}.png", GetCurrentProcessId(), GetTickCount64());
	request->plannedSaveFile = _apiSaveFile;
	_apiLastSaveSize = 0;
	_apiStableTicks = 0;
	request->pageId = PhotoPageIdOf(request->inputFile.wstring());

	const std::weak_ptr<ApiUpscaleRequest> weak = request;
	const uint64_t generation = request->generation;
	ScalingService::Get().SetApiErrorRecorder(
		[weak, generation](HWND, ScalingError, std::string_view context, uint32_t) {
			App::Get().Dispatcher().TryEnqueue([weak, generation, ctx = std::string(context)] {
				if (auto locked = weak.lock(); locked && locked->generation == generation) {
					GalleryService::Get()._FailApiRequest(locked, "scaling error: " + ctx);
				}
			});
		});
	_apiFailureRevoker = StartFailure(winrt::auto_revoke, [weak, generation](GalleryStartFailure) {
		// Не снимаем подписку и не останавливаем сессию изнутри Invoke (правило Event):
		// teardown — следующим оборотом диспетчера, когда Invoke вернёт управление
		App::Get().Dispatcher().TryEnqueue([weak, generation] {
			if (auto locked = weak.lock(); locked && locked->generation == generation) {
				GalleryService::Get()._FailApiRequest(locked, "start failed");
			}
		});
	});

	// Сам старт отложен на фазу -1 шаговой машины: StartPhotoSession требует
	// полностью Idle рантайм, а предыдущая сессия могла ещё останавливаться
	_apiTimer = App::Get().Dispatcher().CreateTimer();
	_apiTimer.IsRepeating(true);
	_apiTimer.Interval(std::chrono::milliseconds(100));
	_apiTimer.Tick([this](auto const&, auto const&) { _ApiTimerTick(); });
	_apiTimer.Start();
	return true;
}

void GalleryService::AbortApiUpscale(std::string_view reason) {
	// Копия, а не член по ссылке: _FailApiRequest сбрасывает _apiCurrent
	auto request = _apiCurrent;
	if (request) {
		_FailApiRequest(request, std::string(reason));
	}
}

void GalleryService::_ApiTimerTick() {
	auto request = _apiCurrent;
	if (!request) return;
	{
		std::lock_guard lock(request->mutex);
		if (request->done) return;
	}
	if (request->cancelled.load(std::memory_order_acquire)) {
		_FailApiRequest(request, "server stopping");
		return;
	}
	if (std::chrono::steady_clock::now() > _apiDeadline) {
		_FailApiRequest(request, "timeout");
		return;
	}

	if (_apiPhase == -1) {
		if (_running) {
			_FailApiRequest(request, "busy: gallery session running");
			return;
		}
		// Idle+retirement спрашиваем задачей на scaling-потоке (владелец состояния — он);
		// ожидание короткое: чужая scaling-сессия (игра) не должна подвешивать запрос надолго.
		if (_apiQueryInFlight) {
			if (_apiQueryFuture.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
			const int idle = _apiQueryFuture.get();
			_apiQueryInFlight = false;
			_apiQueryPromise = nullptr;
			_apiQueryFuture = {};
			if (idle == 0) {
				if (std::chrono::steady_clock::now() > _apiIdleDeadline) {
					_FailApiRequest(request, "busy: scaling session running");
				}
				return;
			}
		} else {
			if (std::chrono::steady_clock::now() > _apiIdleDeadline) {
				_FailApiRequest(request, "busy: scaling session running");
				return;
			}
			_apiQueryPromise = std::make_shared<std::promise<int>>();
			_apiQueryFuture = _apiQueryPromise->get_future();
			_apiQueryInFlight = true;
			if (!ScalingService::Get().QueryScalingIdle(_apiQueryPromise)) {
				_apiQueryInFlight = false;
				_apiQueryPromise = nullptr;
				_apiQueryFuture = {};
			}
			return;
		}
		if (!Start(request->inputFile.parent_path().native(), 0, -1, 0, request->inputFile.native())) {
			_FailApiRequest(request, "start failed");
			return;
		}
		// Отложенное применение сохранённого выбора не нужно: фазу 0 ведёт шаговая машина
		_pendingUpscaler = false;
		_apiPhase = 0;
		return;
	}

	if (_apiPhase == 0) {
		if (!_running) {
			_FailApiRequest(request, "session ended during start");
			return;
		}
		if (!ScalingService::Get().IsScaling()) return;
		if (!_apiVariantApplied) {
			int idx = -2;
			if (request->upscaler.empty()) {
				// Пустое имя — сохранённый выбор галереи, тем же путём, что у обычного старта
				if (!_EnsureUpscalerSnapshot() || _originalFirst.empty()) return;
				const bool profileHasVsr = std::ranges::any_of(_originalFirst,
					[](const EffectOption& effect) { return effect.name == NVIDIA_VFX_VSR_ID; });
				idx = ChooseUpscalerIndex(_upscalerCycle,
					AppSettings::Get().GalleryUpscaler(), _originalFirst[0].name, profileHasVsr);
			} else {
				idx = _MapApiUpscaler(request->upscaler);
			}
			if (idx == -2) {
				_FailApiRequest(request, "unknown upscaler");
				return;
			}
			if (idx == -3) {
				_FailApiRequest(request, "unavailable: upscaler not available");
				return;
			}
			_apiVariantApplied = _ApplyUpscaler(idx, true);
			if (!_apiVariantApplied) return; // повторим следующим тиком
		}
		_apiPhase = 1;
		return;
	}

	if (_apiPhase == 1) {
		if (!_running) {
			_FailApiRequest(request, "session ended");
			return;
		}
		if (_apiQueryInFlight) {
			if (_apiQueryFuture.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
			const int readiness = _apiQueryFuture.get();
			_apiQueryInFlight = false;
			_apiQueryPromise = nullptr;
			_apiQueryFuture = {};
			if (readiness == 0) return;
			_apiPhase = 2;
			ScalingService::Get().SavePhotoUpscaled(_apiSaveFile, request->inputFile.wstring(), true);
			return;
		}
		_apiQueryPromise = std::make_shared<std::promise<int>>();
		_apiQueryFuture = _apiQueryPromise->get_future();
		_apiQueryInFlight = true;
		const auto promise = _apiQueryPromise;
		const uint64_t page = request->pageId;
		const bool posted = ScalingService::Get().QueryPhotoApiReadiness(page, promise);
		if (!posted) {
			_apiQueryInFlight = false;
			_apiQueryPromise = nullptr;
		}
		return;
	}

	if (_apiPhase == 2) {
		// SavePhotoUpscaled при NOT_NEEDED меняет расширение на исходное — ищем оба кандидата
		std::error_code ec;
		fs::path candidate = _apiSaveFile;
		auto size = fs::file_size(candidate, ec);
		if (ec) {
			candidate.replace_extension(request->inputFile.extension());
			size = fs::file_size(candidate, ec);
		}
		if (!ec && size > 0) {
			if (size == _apiLastSaveSize) {
				if (++_apiStableTicks >= 2) {
					// Штатное завершение: таймер и подписку гасим до стопа сессии,
					// чтобы Idle не был принят за провал
					if (_apiTimer) {
						_apiTimer.Stop();
						_apiTimer = nullptr;
					}
					_apiFailureRevoker.Revoke();
					ScalingService::Get().SetApiErrorRecorder(nullptr);
					_apiPhase = 3;
					_StopNow();
					_apiSession = false;
					_apiCurrent = nullptr;
					request->savedFile = candidate;
					_CompleteApiRequest(request, true, "");
				}
			} else {
				_apiLastSaveSize = size;
				_apiStableTicks = 0;
			}
		}
		return;
	}
}

void GalleryService::Stop() {
	// API-сессию пользователь не останавливает: ею владеет шаговая машина сервера
	if (_apiSession) {
		Logger::Get().Warn("Галерея: остановка проигнорирована — идёт API-запрос");
		return;
	}
	_StopNow();
}

void GalleryService::_StopNow() {
	if (!_running) return;
	// Свою фото-сессию останавливаем после очистки; чужую (игра, автомасштабирование)
	// не трогаем - в Scanning галерея ещё ничего не запускала
	const bool ownsPhoto = _photoSessionStarted;
	_Cleanup();
	if (ownsPhoto) {
		ScalingService::Get().StopPhotoSession();
	}
	// Временный файл картинки из буфера удаляем только теперь: до остановки
	// фото-сессии его мог держать декодер. Лучшая попытка: не удалится —
	// уберёт чистка при следующей вставке.
	if (!_clipboardPendingDelete.empty()) {
		std::error_code ec;
		fs::remove(_clipboardPendingDelete, ec);
		_clipboardPendingDelete.clear();
	}
}

void GalleryService::_BuildPlaylist(const std::wstring& folder, bool recursive) {
	_playlist = BuildPhotoPlaylist(folder, recursive);
}

// Переключение на соседний альбом без перезапуска сессии: подменяем плейлист и
// показываем первую декодируемую страницу. Фото-сессия, окно вывода и апскейлер
// остаются те же.
void GalleryService::_SwitchAlbumTo(const std::wstring& path) {
	if (_deleting) return;
	std::error_code ec;
	if (!_folder.empty() && fs::equivalent(path, _folder, ec) && !ec) {
		return;  // уже этот альбом
	}
	_CancelPendingAuto(false);

	// Ограниченный начальный обход, как в Start: UI не блокируем дольше бюджета
	const auto deadline = std::chrono::steady_clock::now() + SWITCH_SCAN_BUDGET;
	const auto now = [] { return std::chrono::steady_clock::now(); };
	const std::stop_token noStop;
	PhotoBatch batch = CollectPhotoBatch(path, true, INITIAL_SCAN_MAX, deadline, noStop, now);
	if (batch.files.empty()) {
		// Пусто и обход закончен - папка действительно пуста; не успели - честно
		// говорим, что быстрый обход не удался (повтор с тем же бюджетом не поможет)
		const wchar_t* key = batch.complete ? L"Gallery_SwitchFolderEmpty" : L"Gallery_SwitchFolderSlow";
		if (HWND scalingWindow = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME)) {
			ToastService::Get().ShowMessageOnWindow({}, _ResourceString(key), scalingWindow,
				std::chrono::seconds(2), true);
		}
		return;
	}
	std::ranges::sort(batch.files);

	// Старый досчёт больше не нужен - его плейлист заменяется
	if (_mergeTimer) {
		_mergeTimer.Stop();
		_mergeTimer = nullptr;
	}
	_scan.reset();
	_playlist = std::move(batch.files);
	_knownPaths.clear();
	_knownPaths.insert(_playlist.begin(), _playlist.end());
	_folder = path;
	_index = 0;
	_pendingResumeIndex = 0;
	// Ручной жест пользователя: возврат к сохранённой странице после финальной
	// сортировки не должен перескакивать на другое место
	_userNavigated = true;
	_openFile.clear();
	_autoSkipCount = 0;
	_lastMergeProgressTick = 0;
	if (!batch.complete && !_StartBackgroundScan()) {
		// Досчёт - необязательная часть: показанная пачка уже есть
		Logger::Get().Warn("Галерея: фоновый досчёт нового альбома не запущен");
	}
	// Первая страница - декодируемая, как в _StartShowFromPlaylist
	if (const auto next = NextDecodableIndex(_index, _playlist.size(), 5,
		[this](size_t i) { return IsDecodablePhotoFile(_playlist[i]); })) {
		_index = *next;
	}
	_ShowCurrent();
	_ResetAutoTimer();
	// Внутри _ShowCurrent сохранение с троттлингом - фиксируем новую сессию принудительно
	_PersistSession(true);
	Logger::Get().Info(fmt::format("Галерея: альбом переключён на {} ({} файлов)",
		StrHelper::UTF16ToUTF8(_folder), _playlist.size()));
}

void GalleryService::_ShowCurrent() {
	if (_index >= _playlist.size()) return;
	// Запрос страницы - первым делом: это единственное, что ждёт пользователь. Остальное (лог, строка состояния
	// с чтением размера файла через WIC, сохранение) может подождать: _ShowCurrent зовётся прямо из LL-хука клавиш
	ScalingService::Get().RequestPhoto(_playlist[_index]);
	_PresentCurrentPage();
}

// Всё, что делается после запроса страницы: лог, строка состояния, предзагрузка
// соседней, сохранение позиции и прогресс. Отделено от запроса, чтобы коммит уже
// подготовленной страницы не просил её заново.
void GalleryService::_PresentCurrentPage() {
	if (_index >= _playlist.size()) return;
	_PrefetchNext();
	Logger::Get().Info(fmt::format("Галерея: {}/{} — {}", _index + 1, _playlist.size(),
		StrHelper::UTF16ToUTF8(_playlist[_index])));
	// Строку состояния обновляем после возврата из хука и один раз на серию нажатий; чтение файла в хуке на
	// загруженной системе съедало бы LowLevelHooksTimeout и тормозило следующее нажатие
	if (!std::exchange(_statusUpdateQueued, true)) {
		App::Get().Dispatcher().TryEnqueue(winrt::DispatcherQueuePriority::Low, [this] {
			_statusUpdateQueued = false;
			if (_running) {
				_UpdateStatusOverlay();
			}
		});
	}
	_PersistSession(false);
	ProgressChanged.Invoke(_index + 1, _playlist.size());
	_RecordBreadcrumb(BreadcrumbOp::ShowPage, _playlist[_index]);
}

// Страница уже запрошена и подготовлена (апскейл готов): отражаем её в UI и позиции
void GalleryService::_CommitPendingPage() {
	_PresentCurrentPage();
}

// Отмена подготовки следующей страницы. restoreCurrent - вернуть конвейер на
// показанную страницу (всё, кроме остановки: там запрашивать нечего).
void GalleryService::_CancelPendingAuto(bool restoreCurrent) {
	if (_pendingAutoPath.empty()) return;
	_pendingAutoPath.clear();
	_upscaleWaitedTicks = 0;
	_autoSkipCount = 0;
	gallery_status::SetHold(false);
	ScalingService::Get().SetPhotoHoldOriginal(false);
	// Возвращаем обычный интервал: во время подготовки был короткий опрос
	if (restoreCurrent && _autoTimer && _intervalSeconds > 0) {
		// Возвращаем обычный интервал: во время подготовки был короткий опрос.
		// При остановке (_Cleanup, restoreCurrent=false) таймер не перезапускаем.
		_autoTimer.Stop();
		_autoTimer.Interval(IntervalMilliseconds(_intervalSeconds));
		if (!_paused) {
			_autoTimer.Start();
		}
	}
	if (restoreCurrent && !_playlist.empty()) {
		_index = std::min(_index, _playlist.size() - 1);
		// Источник держит последний ещё не обработанный запрос: это best-effort,
		// страница, уже ушедшая в конвейер, может кратко мелькнуть
		ScalingService::Get().RequestPhoto(_playlist[_index]);
	}
}

// Положение нужно, чтобы «Продолжить» на главной странице вернула к тому же фото.
// Пишется вся конфигурация, поэтому при быстром листании — не чаще раза в несколько
// секунд, а при остановке (в том числе внешнюю) всегда.
void GalleryService::_PersistSession(bool force) noexcept {
	if (_clipboardSession || _apiSession) return;
	if (_folder.empty()) return;

	const uint32_t tick = GetTickCount();
	if (!force && tick - _lastPersistTick < 3000) return;
	_lastPersistTick = tick;

	AppSettings::Get().GalleryLastSession(_folder, static_cast<uint32_t>(_index),
		static_cast<uint32_t>(_playlist.size()));
}

// Какой кадр предзагружать следующим — в ту сторону, куда пользователь сейчас
// листает. Обратная прокрутка колесом на «вперёд»-предзагрузке всегда идёт по
// холодному следу: по логам переключения декод занимает p50 ~40 мс и p90 ~63 мс,
// то есть почти всю задержку страницы, и это единственное, что можно убрать вперёд.
static size_t PhotoPrefetchIndex(size_t current, size_t count, int direction) noexcept {
	if (count == 0) {
		return 0;
	}
	return direction < 0 ? (current + count - 1) % count : (current + 1) % count;
}

//  подсказка фоновому предзагрузчику:decode следующую по направлению хода
// фотографию. Это эвристика: попадание не гарантировано (HOME/END, прыжки), зато
// обычный путь декодирования на месте остаётся запасным.
void GalleryService::_PrefetchNext() {
	if (_playlist.empty()) return;
	const size_t next = PhotoPrefetchIndex(_index, _playlist.size(), _stepDirection);
	ScalingService::Get().RequestPhotoPrefetch(_playlist[next]);
}

// Проценты строки состояния: во сколько раз фото будет увеличен или уменьшен при
// подгонке под экран (Fit сохраняет пропорции, поэтому min по сторонам). 100% —
// родной размер файла ровно вписывается в кадр, то есть апскейл не нужен.
static double PhotoScalePercent(UINT width, UINT height, UINT frameWidth, UINT frameHeight) noexcept {
	if (width == 0 || height == 0 || frameWidth == 0 || frameHeight == 0) {
		return 0.0;
	}
	return std::min(static_cast<double>(frameWidth) / width,
		static_cast<double>(frameHeight) / height) * 100.0;
}

// Строка информации: "3 / 5001 · 155%". Проценты показывают, во сколько раз
// фото будет увеличено/уменьшен при подгонке под экран (режим Fit сохраняет
// пропорции, поэтому масштаб = min по сторонам); 100% — родной размер файла
// Где на экране фото: окно вывода, а пока его нет (старт сессии, перезапуск при смене апскейлера) -
// сцена фото, она уже стоит на мониторе показа. Основной монитор - только если нет ни того, ни другого,
// иначе на втором мониторе строка и меню уезжали на основной.
static RECT PhotoFrameRect() noexcept {
	RECT rect{};
	for (const wchar_t* cls : { CommonSharedConstants::SCALING_WINDOW_CLASS_NAME, ScalingService::PHOTO_STAGE_CLASS_NAME }) {
		if (HWND hwnd = Win32Helper::FindOwnWindow(cls); hwnd && IsWindowVisible(hwnd) && GetWindowRect(hwnd, &rect)) return rect;
	}
	Logger::Get().Info("Галерея: окно фото не найдено - строка состояния на основном мониторе");
	return { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
}

void GalleryService::_UpdateStatusOverlay() {
	if (_apiSession) return;
	std::wstring percent = L"?";

	// Пока фото не на экране (первая страница, перезапуск при смене апскейлера), окна вывода нет: строка встала бы
	// по окну-сцене не туда и с неверным процентом. Ждём окно вывода и показываем строку вместе с фото.
	HWND output = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME);
	if (!output || !IsWindowVisible(output)) {
		if (!_statusRetryTimer) {
			_statusRetryTimer = App::Get().Dispatcher().CreateTimer();
			_statusRetryTimer.Interval(std::chrono::milliseconds(100));
			_statusRetryTimer.IsRepeating(false);
			_statusRetryTimer.Tick([this](auto const&, auto const&) {
				if (_running) _UpdateStatusOverlay();
			});
		}
		_statusRetryTimer.Start();
		return;
	}
	const RECT frameRect = PhotoFrameRect();

	// Плейлист мог опустеть или страницу могли удалить, пока строка ждала окна
	if (_index >= _playlist.size()) {
		return;
	}
	if (UINT w = 0, h = 0; gallery_status::TryGetImageSize(_playlist[_index], w, h)) {
		percent = fmt::format(L"{:.0f}%", PhotoScalePercent(w, h,
			static_cast<UINT>(frameRect.right - frameRect.left),
			static_cast<UINT>(frameRect.bottom - frameRect.top)));
	}

	gallery_status::Update(
		fmt::format(L"{} / {}  ·  {}", _index + 1, _playlist.size(), percent), frameRect);
	// Update сбросил подсветку; если она уже была показана и курсор всё ещё над
	// счётчиком (иначе придёт WM_MOUSEMOVE и снимет), возвращаем её.
	if (_hoverHighlighted) {
		gallery_status::SetHighlight(true);
	}
}

void GalleryService::_ResetAutoTimer() {
	// После опросов ожидания апскейла интервал мог быть коротким - вернуть обычный
	_upscaleWaitedTicks = 0;
	if (!_autoTimer || _paused || _intervalSeconds <= 0) return;
	// Stop+Start — единственный способ сбросить отсчёт у DispatcherQueueTimer
	_autoTimer.Stop();
	_autoTimer.Interval(IntervalMilliseconds(_intervalSeconds));
	_autoTimer.Start();
}

bool GalleryService::_EnsureAutoTimer() {
	if (_intervalSeconds <= 0 || _autoTimer) {
		return true;
	}
	try {
		_autoTimer = App::Get().Dispatcher().CreateTimer();
		_autoTimer.IsRepeating(true);
		_autoTimer.Interval(IntervalMilliseconds(_intervalSeconds));
		_autoTimer.Tick([this](auto const&, auto const&) {
			if (_paused || _playlist.empty() || _deleting || _menuOpen || _settingsOpen) return;
			// Compare показывает оригинал поверх всего: подготовку следующей страницы
			// под ним не ведём (удержание оригинал и так не подавляет)
			if (ScalingService::Get().IsPhotoPassThroughActive()) {
				_CancelPendingAuto(true);
				return;
			}
			if (!_pendingAutoPath.empty()) {
				// Следующая страница уже запрошена под удержанием: ждём её апскейл,
				// не показывая оригинал. Переключение только по готовности.
				const bool ready = gallery_status::IsUpscaleReady(PhotoPageIdOf(_pendingAutoPath));
				if (_WaitForUpscale(ready)) {
					if (_upscaleWaitedTicks < MAX_PENDING_WAIT_TICKS) {
						return;
					}
					// Не дождались (битая страница, отброшенный запрос, пропавшее окно):
					// НЕ показываем её. Удержание остаётся, готовим следующую страницу -
					// так пропускаем нечитаемые, пока не найдётся готовая, и не краснеем.
					const std::wstring skipped = _pendingAutoPath;
					Logger::Get().Info(fmt::format(
						"Галерея: апскейл страницы не дождались за {} с, пропускаем: {}",
						MAX_PENDING_WAIT_TICKS / 10, StrHelper::UTF16ToUTF8(skipped)));
					_upscaleWaitedTicks = 0;
					++_autoSkipCount;
					const auto skippedIt = std::find(_playlist.begin(), _playlist.end(), skipped);
					if (skippedIt == _playlist.end()) {
						// Страницы больше нет в плейлисте: возвращаемся на показанную
						_CancelPendingAuto(true);
					} else if (_playlist.size() > 1 && _autoSkipCount < _playlist.size()) {
						_pendingAutoPath =
							_playlist[(static_cast<size_t>(skippedIt - _playlist.begin()) + 1) % _playlist.size()];
						ScalingService::Get().RequestPhoto(_pendingAutoPath);
					} else {
						// Обход всего альбома не нашёл готовой страницы: не держим кадр вечно,
						// останавливаем автолистание на последнем хорошем кадре
						Logger::Get().Info("Галерея: готовых страниц не осталось, автолистание остановлено");
						_CancelPendingAuto(true);
						_SetPaused(true);
					}
					// Пропуск не меняет _index: resume-логика не затрагивается
					return;
				}
				_upscaleWaitedTicks = 0;
				_autoTimer.Stop();
				_autoTimer.Interval(IntervalMilliseconds(_intervalSeconds));
				_autoTimer.Start();
				gallery_status::SetHold(false);
				ScalingService::Get().SetPhotoHoldOriginal(false);
				const auto it = std::find(_playlist.begin(), _playlist.end(), _pendingAutoPath);
				_pendingAutoPath.clear();
				if (it != _playlist.end()) {
					// Страница подготовлена: коммит без повторного RequestPhoto
					_index = static_cast<size_t>(it - _playlist.begin());
					_stepDirection = 1;
					_userNavigated = true;
					_autoSkipCount = 0;
					_CommitPendingPage();
				} else {
					// Пока готовили, досчёт пересортировал плейлист и страницы не стало:
					// возвращаем конвейер на показанную
					_index = std::min(_index, _playlist.size() - 1);
					ScalingService::Get().RequestPhoto(_playlist[_index]);
				}
				return;
			}
			// Ждём готовности ТЕКУЩЕЙ страницы: иначе бэкенд бросит её апскейл.
			// Ограниченно: если после стартовой смены апскейлера состояние не пришло
			// (гонка), не замираем навсегда - начинаем готовить следующую страницу.
			const bool ready = gallery_status::IsUpscaleReady(PhotoPageIdOf(_playlist[_index]));
			if (_WaitForUpscale(ready)) {
				if (_upscaleWaitedTicks < MAX_START_WAIT_TICKS) {
					return;
				}
				Logger::Get().Info("Галерея: апскейл текущей страницы не дождались за 5 с, готовим следующую");
				_upscaleWaitedTicks = 0;
			}
			// Текущая готова: готовим следующую, но страницу и счётчик не меняем,
			// пока её апскейл не будет готов
			_upscaleWaitedTicks = 0;
			_pendingAutoPath = _playlist[(_index + 1) % _playlist.size()];
			gallery_status::SetHold(true);
			ScalingService::Get().SetPhotoHoldOriginal(true);
			ScalingService::Get().RequestPhoto(_pendingAutoPath);
			_autoTimer.Stop();
			_autoTimer.Interval(UPSCALE_POLL);
			_autoTimer.Start();
		});
		return true;
	} catch (const winrt::hresult_error& e) {
		Logger::Get().ComError("Таймер автолистания галереи не создан", e.code());
		_autoTimer = nullptr;
		return false;
	}
}

void GalleryService::_ApplyInterval(double seconds) {
	const double normalized = NormalizeGalleryInterval(seconds);
	// Новый интервал начинает отсчёт ожидания апскейла заново
	_upscaleWaitedTicks = 0;
	// Interval у живого таймера меняется только после Stop
	if (_autoTimer) {
		_autoTimer.Stop();
	}
	_intervalSeconds = normalized;
	// Интервал живёт в настройках: следующий запуск (в т.ч. из CLI) возьмёт его же
	AppSettings::Get().GalleryInterval(normalized);
	if (normalized > 0) {
		if (_EnsureAutoTimer()) {
			_autoTimer.Interval(IntervalMilliseconds(normalized));
			if (!_paused) {
				_autoTimer.Start();
			}
		}
	} else if (_autoTimer) {
		_autoTimer = nullptr;
	}
	try {
		IntervalChanged.Invoke(_intervalSeconds);
	} catch (...) {
		Logger::Get().Error("Подписчик IntervalChanged бросил исключение");
	}
}

// Не готово - продлеваем ожидание: короткий опрос и запись в лог раз в 5 с.
// true - тик закончен, переключать рано. Таймаута нет: пользователь просил
// не переключать страницу, пока апскейл следующей не готов.
bool GalleryService::_WaitForUpscale(bool ready) {
	if (ready) {
		_upscaleWaitedTicks = 0;
		return false;
	}
	++_upscaleWaitedTicks;
	if (_upscaleWaitedTicks % UPSCALE_WAIT_LOG_TICKS == 0) {
		Logger::Get().Info(fmt::format("Галерея: ждём апскейл {} с", _upscaleWaitedTicks / 10));
	}
	_autoTimer.Stop();
	_autoTimer.Interval(UPSCALE_POLL);
	_autoTimer.Start();
	return true;
}

void GalleryService::_SetPaused(bool paused) {
	if (paused) {
		// Пауза отменяет подготовку следующей страницы
		_CancelPendingAuto(true);
	}
	_paused = paused;
	if (_paused) {
		if (_autoTimer) {
			_autoTimer.Stop();
		}
	} else if (_intervalSeconds > 0) {
		// после интервала 0 таймера может не быть - пауза/возобновление должны его вернуть
		_EnsureAutoTimer();
		// ручное действие не должно порождать мгновенный автопереход
		_ResetAutoTimer();
	}
	_RecordBreadcrumb(BreadcrumbOp::Pause, {});
}

// Наведение на счётчик: one-shot таймер 300 мс на UI-потоке подсвечивает окно
// статуса. Создаётся на старте показа.
void GalleryService::_EnsureHoverTimer() {
	if (_hoverTimer) return;
	try {
		_hoverTimer = App::Get().Dispatcher().CreateTimer();
		_hoverTimer.IsRepeating(false);
		_hoverTimer.Interval(HOVER_DELAY);
		_hoverTimer.Tick([this](auto const&, auto const&) {
			// Поздний Tick после остановки показа или ухода курсора не трогает
			// скрытое окно и не подсвечивает счётчик без наведения
			if (!_running || !_hoverActive || !gallery_status::IsVisible()) return;
			_hoverHighlighted = true;
			gallery_status::SetHighlight(true);
		});
	} catch (const winrt::hresult_error& e) {
		Logger::Get().ComError("Галерея: таймер наведения счётчика не создан", e.code());
		_hoverTimer = nullptr;
	}
}

// Курсор из LL-хука против прямоугольника окна статуса (экранные координаты)
void GalleryService::_UpdateCounterHover(POINT pt) {
	if (!_hoverTimer) return;
	// Из LL-хука не логируем напрямую (LowLevelHooksTimeout): только короткая задача
	const auto logLater = [](const char* message) {
		App::Get().Dispatcher().TryEnqueue([message] { Logger::Get().Info(message); });
	};
	RECT counter{};
	const bool inside = gallery_status::GetScreenRect(counter) && PtInRect(&counter, pt);
	if (inside) {
		if (!_hoverActive) {
			_hoverActive = true;
			_hoverTimer.Stop();
			_hoverTimer.Start();
			logLater("Галерея: курсор над счётчиком");
		}
		return;
	}
	if (_hoverActive) {
		_hoverActive = false;
		_hoverHighlighted = false;
		_hoverTimer.Stop();
		// Безусловно: подсветка могла быть восстановлена после Update
		gallery_status::SetHighlight(false);
		logLater("Галерея: курсор ушёл со счётчика");
	}
}

// --- Диагностика повреждения кучи ------------------------------------------
// Крошки и crash-лог живут по правилам «повреждённого процесса»: никаких
// аллокаций, блокировок и исключений; только стек, фиксированные буферы и
// WriteFile.

static wchar_t* _AppendW(wchar_t* out, const wchar_t* text) noexcept {
	while (*text) *out++ = *text++;
	return out;
}

// Усечённая строка: длинный путь не съедает место остальных крошек
static wchar_t* _AppendWLimit(wchar_t* out, const wchar_t* text, size_t limit) noexcept {
	size_t written = 0;
	while (*text && written < limit) {
		*out++ = *text++;
		++written;
	}
	if (*text) {
		*out++ = L'.';
		*out++ = L'.';
		*out++ = L'.';
	}
	return out;
}

static wchar_t* _AppendHexW(wchar_t* out, uint64_t value) noexcept {
	static constexpr wchar_t DIGITS[] = L"0123456789ABCDEF";
	wchar_t digits[16];
	int count = 0;
	do {
		digits[count++] = DIGITS[value & 0xF];
		value >>= 4;
	} while (value);
	while (count) *out++ = digits[--count];
	return out;
}

static wchar_t* _AppendDecW(wchar_t* out, uint64_t value) noexcept {
	wchar_t digits[20];
	int count = 0;
	do {
		digits[count++] = static_cast<wchar_t>(L'0' + value % 10);
		value /= 10;
	} while (value);
	while (count) *out++ = digits[--count];
	return out;
}

// Двузначное поле времени: 7 -> «07»
static wchar_t* _Append2W(wchar_t* out, WORD value) noexcept {
	if (value < 10) *out++ = L'0';
	return _AppendDecW(out, value);
}

void GalleryService::_RecordBreadcrumb(BreadcrumbOp op, std::wstring_view path) noexcept {
	const uint32_t slotIndex = _breadcrumbNext.fetch_add(1, std::memory_order_acq_rel);
	Breadcrumb& slot = _breadcrumbs[slotIndex % BREADCRUMB_COUNT];
	const uint64_t sequence = slot.sequence.load(std::memory_order_relaxed);
	slot.sequence.store(sequence + 1, std::memory_order_relaxed);  // нечётный: пишем
	std::atomic_thread_fence(std::memory_order_release);
	slot.tick = GetTickCount64();
	slot.page = static_cast<uint32_t>(_index);
	slot.total = static_cast<uint32_t>(_playlist.size());
	slot.operation = static_cast<uint32_t>(op);
	const size_t length = std::min(path.size(), std::size(slot.path) - 1);
	if (length) {
		memcpy(slot.path, path.data(), length * sizeof(wchar_t));
	}
	slot.path[length] = 0;
	slot.sequence.store(sequence + 2, std::memory_order_release);  // чётный: готово
	if (_heapChecksEnabled.load(std::memory_order_relaxed) && _diagnosticWake) {
		_diagnosticWake.SetEvent();
	}
}

void GalleryService::_StartHeapChecks() {
	if (_heapChecksEnabled.load()) return;
	if (!_diagnosticWake &&
		FAILED(_diagnosticWake.create(wil::EventOptions::None))) {
		Logger::Get().Win32Error("Галерея: событие диагностики кучи не создано");
		return;
	}
	_heapChecksEnabled.store(true);
	_vectoredHandler = AddVectoredExceptionHandler(1, _VectoredHandler);
	_previousUnhandledFilter = SetUnhandledExceptionFilter(_UnhandledFilter);
	_heapCheckThread = std::jthread([this](std::stop_token stop) { _HeapCheckThreadProc(stop); });
	Logger::Get().Info("Галерея: диагностика кучи включена");
}

void GalleryService::_StopHeapChecks() {
	if (!_heapChecksEnabled.exchange(false)) return;
	if (_heapCheckThread.joinable()) {
		_heapCheckThread.request_stop();
		if (_diagnosticWake) {
			_diagnosticWake.SetEvent();
		}
		_heapCheckThread.join();
	}
	if (_vectoredHandler) {
		RemoveVectoredExceptionHandler(_vectoredHandler);
		_vectoredHandler = nullptr;
	}
	SetUnhandledExceptionFilter(_previousUnhandledFilter);
	_previousUnhandledFilter = nullptr;
	Logger::Get().Info("Галерея: диагностика кучи выключена");
}

void GalleryService::_SetHeapChecks(bool enabled) {
	AppSettings::Get().GalleryHeapChecks(enabled);
	if (enabled) {
		_StartHeapChecks();
	} else {
		_StopHeapChecks();
	}
}

bool GalleryService::SetApiServerEnabled(bool enabled) {
	if (enabled) {
		if (!GalleryApiServer::Get().SetEnabled(true,
			AppSettings::Get().GalleryApiPort(), AppSettings::Get().GalleryApiToken())) {
			return false;
		}
		AppSettings::Get().GalleryApiServer(true);
		return true;
	}
	AppSettings::Get().GalleryApiServer(false);
	AbortApiUpscale();
	GalleryApiServer::Get().SetEnabled(false, 0, "", false);
	return true;
}

bool GalleryService::SetApiServerPort(uint32_t port) {
	AppSettings& settings = AppSettings::Get();
	const uint32_t oldPort = settings.GalleryApiPort();
	if (port == oldPort) {
		return true;
	}
	if (!settings.GalleryApiServer()) {
		settings.GalleryApiPort(port);
		return true;
	}
	// Синхронный перезапуск: фоновая чистка тогла блокирует старт guard'ом
	// _cleanupFinished. Остановка с ожиданием обработчиков — до ~3 с на UI-потоке
	// (редкое явное действие в настройках); обработчики выходят по _stopping,
	// диспетчер для этого не нужен, дедлока нет.
	AbortApiUpscale("api port changed");
	const std::string token = settings.GalleryApiToken();
	GalleryApiServer::Get().SetEnabled(false, 0, "", true);
	if (!GalleryApiServer::Get().SetEnabled(true, port, token)) {
		// Новый порт занят/недоступен: вернуть старый, настройку не трогаем
		if (GalleryApiServer::Get().SetEnabled(true, oldPort, token)) {
			return false;
		}
		// Не удалось даже вернуться: API фактически выключен, отражаем в настройке
		settings.GalleryApiServer(false);
		return false;
	}
	settings.GalleryApiPort(port);
	return true;
}

// Отдельный поток: HeapValidate обходит весь процессный heap под его блокировкой,
// на UI-потоке это заморозило бы показ. Проверка - после операции и не чаще раза в секунду.
void GalleryService::_HeapCheckThreadProc(std::stop_token stop) noexcept {
	uint64_t lastCheck = 0;
	while (!stop.stop_requested()) {
		_diagnosticWake.wait();
		if (stop.stop_requested()) break;
		const uint64_t now = GetTickCount64();
		if (now - lastCheck < 1000) continue;
		lastCheck = now;
		if (HeapValidate(GetProcessHeap(), 0, nullptr)) continue;
		// Latch: один отчёт, дальше поток выходит и не мешает остановке
		_WriteDiagnosticReport(0xC0000374, nullptr, L"HeapValidate failed");
		App::Get().Dispatcher().TryEnqueue([] {
			Logger::Get().Error("Галерея: куча повреждена, показ остановлен (см. gallery-crash.log)");
			GalleryService::Get().Stop();
		});
		break;
	}
}

LONG CALLBACK GalleryService::_VectoredHandler(EXCEPTION_POINTERS* info) noexcept {
	if (!info || !info->ExceptionRecord ||
		info->ExceptionRecord->ExceptionCode != 0xC0000374) {
		// Штатные first-chance AV из WinRT/D3D/CRT не трогаем: для них есть unhandled filter
		return EXCEPTION_CONTINUE_SEARCH;
	}
	_WriteDiagnosticReport(info->ExceptionRecord->ExceptionCode,
		info->ExceptionRecord->ExceptionAddress, L"heap corruption (VEH)");
	return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI GalleryService::_UnhandledFilter(EXCEPTION_POINTERS* info) noexcept {
	// Порчу кучи уже отчитал VEH - второй отчёт не нужен
	if (info && info->ExceptionRecord &&
		info->ExceptionRecord->ExceptionCode != 0xC0000374) {
		_WriteDiagnosticReport(info->ExceptionRecord->ExceptionCode,
			info->ExceptionRecord->ExceptionAddress, L"unhandled exception");
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

void GalleryService::_WriteDiagnosticReport(uint32_t code, const void* address,
	const wchar_t* kind) noexcept {
	// Рекурсия: если обработчик сам упадёт, ОС позовёт его снова на этом же потоке
	static thread_local bool inHandler = false;
	if (inHandler) return;
	inHandler = true;
	struct Guard {
		bool& flag;
		~Guard() { flag = false; }
	} guard{ inHandler };

	wchar_t buffer[8192];
	wchar_t* out = buffer;
	*out++ = 0xFEFF;  // UTF-16LE BOM; в существующий файл не пишется (см. ниже)
	SYSTEMTIME time{};
	GetLocalTime(&time);
	out = _AppendDecW(out, time.wYear);
	*out++ = L'-';
	out = _Append2W(out, time.wMonth);
	*out++ = L'-';
	out = _Append2W(out, time.wDay);
	*out++ = L' ';
	out = _Append2W(out, time.wHour);
	*out++ = L':';
	out = _Append2W(out, time.wMinute);
	*out++ = L':';
	out = _Append2W(out, time.wSecond);
	out = _AppendW(out, L" GMagpie: ");
	out = _AppendW(out, kind);
	out = _AppendW(out, L" code=0x");
	out = _AppendHexW(out, code);
	out = _AppendW(out, L" address=0x");
	out = _AppendHexW(out, reinterpret_cast<uintptr_t>(address));
	out = _AppendW(out, L" thread=");
	out = _AppendDecW(out, GetCurrentThreadId());
	out = _AppendW(out, L"\r\n");

	void* frames[32]{};
	const USHORT frameCount = RtlCaptureStackBackTrace(0, 32, frames, nullptr);
	out = _AppendW(out, L"stack:\r\n");
	for (USHORT i = 0; i < frameCount && out < buffer + std::size(buffer) - 80; ++i) {
		out = _AppendW(out, L"  ");
		out = _AppendHexW(out, reinterpret_cast<uintptr_t>(frames[i]));
		out = _AppendW(out, L"\r\n");
	}

	out = _AppendW(out, L"breadcrumbs:\r\n");
	auto& self = GalleryService::Get();
	// Хронологически: от самой старой записи кольца к самой новой
	const uint32_t oldest = self._breadcrumbNext.load(std::memory_order_acquire) % BREADCRUMB_COUNT;
	for (uint32_t k = 0; k < BREADCRUMB_COUNT && out < buffer + std::size(buffer) - 400; ++k) {
		const Breadcrumb& slot = self._breadcrumbs[(oldest + k) % BREADCRUMB_COUNT];
		// Классический seq-lock: снимок до и после копии полей; принимаем только
		// чётный и неизменившийся номер, иначе данные рваные
		uint64_t first = 0, second = 0, tick = 0;
		uint32_t page = 0, total = 0, operation = 0;
		wchar_t path[BREADCRUMB_PATH]{};
		bool accepted = false;
		for (int attempt = 0; attempt < 4 && !accepted; ++attempt) {
			first = slot.sequence.load(std::memory_order_acquire);
			if (first == 0) break;
			if (first & 1) continue;
			tick = slot.tick;
			page = slot.page;
			total = slot.total;
			operation = slot.operation;
			memcpy(path, slot.path, sizeof(path));
			path[BREADCRUMB_PATH - 1] = 0;  // даже повреждённый путь не читаем за буфером
			std::atomic_thread_fence(std::memory_order_acquire);
			second = slot.sequence.load(std::memory_order_relaxed);
			accepted = first == second;
		}
		if (first == 0) continue;
		if (!accepted) {
			out = _AppendW(out, L"  [запись не завершена, данные могут быть неполными]\r\n");
			continue;
		}
		out = _AppendW(out, L"  page=");
		out = _AppendDecW(out, page);
		out = _AppendW(out, L"/");
		out = _AppendDecW(out, total);
		out = _AppendW(out, L" op=");
		out = _AppendDecW(out, operation);
		out = _AppendW(out, L" tick=");
		out = _AppendDecW(out, tick);
		out = _AppendW(out, L" path=");
		out = _AppendWLimit(out, path, 120);
		out = _AppendW(out, L"\r\n");
	}
	out = _AppendW(out, L"\r\n");

	wchar_t path[MAX_PATH];
	const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
	if (length == 0 || length >= MAX_PATH) return;
	wchar_t* slash = wcsrchr(path, L'\\');
	if (!slash) return;
	wchar_t* end = slash + 1;
	const wchar_t* suffix = L"logs\\gallery-crash.log";
	size_t needed = 0;
	while (suffix[needed]) ++needed;
	if (static_cast<size_t>(path + MAX_PATH - end) < needed + 1) return;  // не переполняем буфер
	memcpy(end, suffix, (needed + 1) * sizeof(wchar_t));

	HANDLE file = CreateFileW(path, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
		FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return;
	wchar_t* begin = buffer;
	LARGE_INTEGER fileSize{};
	if (GetFileSizeEx(file, &fileSize) && fileSize.QuadPart > 0) {
		begin = buffer + 1;  // BOM уже есть в существующем файле
	}
	DWORD written = 0;
	WriteFile(file, begin, static_cast<DWORD>((out - begin) * sizeof(wchar_t)), &written, nullptr);
	CloseHandle(file);
}

// Заменив первый эффект, перегружаем цепь на лету. Позиция -1 соответствует
// оригинальному эффекту профиля; выход за границы цикла restores её.
// Позиция в цикле апскейлеров: -1 — «как в профиле» (то, с чем сессию
// запустили), 0..cycleSize-1 — безопасный список ресемплеров. Шаг ±1 с переходом
// через край в обе стороны — им же листается список (Num6). Отдельная функция
// потому, что арифметика со «-1 как первым элементом» — классическое место
// off-by-one. silent=true — без тоста: при выборе из списка список и есть отклик.
// Какую страницу показать после удаления текущего файла из плейлиста: на её место
// встаёт следующая (тот же индекс), с последней страницы — сдвиг на одну назад.
// nullopt — альбом опустел, показ нужно остановить.
static std::optional<size_t> PhotoIndexAfterDelete(size_t index, size_t oldSize) noexcept {
	if (oldSize == 0) {
		return std::nullopt;
	}
	const size_t newSize = oldSize - 1;
	if (newSize == 0) {
		return std::nullopt;
	}
	if (index >= newSize) {
		return newSize - 1;
	}
	return index;
}

bool GalleryService::_EnsureUpscalerSnapshot() {
	// Пустой список других апскейлеров - не повод прятать раздел: текущий режим меню показывает всегда
	if (_cyclePos != -2) return true;

	_originalFirst = ScalingService::Get().PhotoEffectsSnapshot();
	if (_originalFirst.empty()) return false;
	// Эффект профиля и строка цикла с тем же id — одна и та же строка списка:
	// для профиля «RTX Video VSR Ultra» список показывал два «RTX VSR», а выбор
	// из цикловой копии терял параметры профиля. Оригинал остаётся первой строкой
	// (_cyclePos = -1), из цикла такой id убирается.
	std::erase(_upscalerCycle, _originalFirst[0].name);
	_cyclePos = -1;
	return true;
}

bool GalleryService::_ApplyUpscaler(int next, bool silent) {
	Logger::Get().Info(fmt::format("Галерея: выбор апскейлера next={} текущий={}", next, _cyclePos));
	// Явный выбор из меню важнее отложенного на старте
	if (!silent) _pendingUpscaler = false;
	if (!_EnsureUpscalerSnapshot() || next < -1 ||
		next >= static_cast<int>(_upscalerCycle.size())) {
		return false;
	}
	const auto saveChoice = [this, next] {
		if (_originalFirst.empty()) return;
		AppSettings::Get().GalleryUpscaler(
			next == -1 ? _originalFirst[0].name : _upscalerCycle[next]);
	};
	if (next == _cyclePos) {
		// Желаемое состояние уже на экране; явный выбор всё равно запоминаем, иначе
		// выбор строки «оригинал профиля» при текущем -1 не обновил бы сохранённое
		if (!silent) saveChoice();
		return true;
	}

	std::vector<EffectOption> effects = _originalFirst;
	std::wstring displayName;
	if (next == -1) {
		displayName = UpscalerDisplayName(_originalFirst[0].name);
	} else {
		const bool deblur = _upscalerCycle[next] == VSR_DEBLUR_ID;
		EffectOption& first = effects[0];
		first.name = deblur ? std::string(NVIDIA_VFX_VSR_ID) : _upscalerCycle[next];
		first.parameters.clear();
		const auto info = EffectsService::Get().GetEffect(StrHelper::UTF8ToUTF16(first.name));
		if (info && info->CanScale()) {
			// единственный ресайл делает первый эффект — как при запуске сессии
			first.scalingType = ScalingType::Fit;
			first.scale = { 1.f, 1.f };
		} else {
			// Кратность зашита в эффекте (ACNet - ровно 2x): масштаб от профиля ему не задаём, до кадра доводит
			// нормализующая стадия
			first.scalingType = ScalingType::Normal;
			first.scale = { 1.f, 1.f };
		}
		if (deblur) {
			// Увеличение - с качеством VSR из профиля, если профиль и так на VSR
			if (_originalFirst[0].name == NVIDIA_VFX_VSR_ID) {
				first.parameters = _originalFirst[0].parameters;
			}
			// Сначала Deblur в исходном размере (category 4 - Deblur, strength 3 - самый сильный), потом увеличение VSR.
			// Между ними копия Nearest 1:1: выход одного VSR нельзя второй раз привязать к CUDA входом другого
			// (NvCVImage_InitFromD3D11Texture: invalid resource handle)
			EffectOption deblurStage{ .name = std::string(NVIDIA_VFX_VSR_ID) };
			deblurStage.parameters["category"] = 4.f;
			deblurStage.parameters["strength"] = 3.f;
			effects.insert(effects.begin(), { std::move(deblurStage), EffectOption{ .name = "Nearest" } });
		}
		displayName = UpscalerDisplayName(_upscalerCycle[next]);
	}

	if (!ScalingService::Get().RestartPhotoEffects(std::move(effects), /*softRestart=*/true)) {
		Logger::Get().Error("Галерея: перегрузка цепи эффектов не удалась");
		return false;
	}
	_cyclePos = next;
	if (!_apiSession) saveChoice();

	// Смена эффекта делается пересозданием сессии, а новая сессия загружает первую
	// фотографию — сразу наводим обратно на текущую страницу, иначе выбор апскейлера
	// сбрасывал показ на первую страницу альбома
	if (!_playlist.empty()) {
		ScalingService::Get().RequestPhoto(_playlist[_index]);
	}

	if (!silent) {
		if (HWND scalingWindow = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME)) {
			ToastService::Get().ShowMessageOnWindow({},
				fmt::format(fmt::runtime(_ResourceString(L"Gallery_UpscalerToast")), displayName),
				scalingWindow, std::chrono::seconds(2), true);
		}
	}
	_RecordBreadcrumb(BreadcrumbOp::Upscaler, {});
	return true;
}

// Отложенный на старте выбор: применяется, только когда сессия действительно в
// Scaling, меню/окно закрыты и снимок цепи уже есть. Флаг снимается лишь при
// успехе - неудачная попытка повторится на следующем событии/закрытии окна.
bool GalleryService::_TryApplyPendingUpscaler() {
	if (!_pendingUpscaler) return false;
	if (_menuOpen || _settingsOpen || !_running || !ScalingService::Get().IsScaling()) return false;
	if (!_EnsureUpscalerSnapshot()) return false;
	const bool profileHasVsr = std::ranges::any_of(_originalFirst,
		[](const EffectOption& effect) { return effect.name == NVIDIA_VFX_VSR_ID; });
	const int choice = ChooseUpscalerIndex(_upscalerCycle,
		AppSettings::Get().GalleryUpscaler(), _originalFirst[0].name, profileHasVsr);
	if (!_ApplyUpscaler(choice, true)) return false;
	_pendingUpscaler = false;
	return true;
}

// Папка избранного для фото: из настроек, а по умолчанию - favorite рядом с папкой фото (..\favorite)
static std::filesystem::path FavoriteFolderFor(const std::filesystem::path& photo) {
	if (const auto& custom = AppSettings::Get().GalleryFavoriteFolder(); !custom.empty()) {
		return custom;
	}
	const std::filesystem::path folder = photo.parent_path();
	const std::filesystem::path parent = folder.parent_path();
	// У папки в корне диска родителя нет - тогда favorite внутри неё
	return (parent.empty() || parent == folder ? folder : parent) / L"favorite";
}

// Переместить фото в избранное; занятое имя получает суффикс « (2)», « (3)»...
static bool MoveToFavorites(const std::filesystem::path& photo) {
	const std::filesystem::path folder = FavoriteFolderFor(photo);
	std::error_code ec;
	std::filesystem::create_directories(folder, ec);
	if (ec) {
		Logger::Get().Error(fmt::format("Галерея: папка избранного не создана: {} ({})",
			StrHelper::UTF16ToUTF8(folder.native()), ec.message()));
		return false;
	}
	std::filesystem::path target = folder / photo.filename();
	for (int n = 2; std::filesystem::exists(target, ec); ++n) {
		target = folder / (photo.stem().native() + L" (" + std::to_wstring(n) + L")" + photo.extension().native());
	}
	if (!MoveFileExW(photo.c_str(), target.c_str(), MOVEFILE_COPY_ALLOWED)) {
		Logger::Get().Win32Error(fmt::format("Галерея: фото не перемещено в избранное: {}",
			StrHelper::UTF16ToUTF8(target.native())));
		return false;
	}
	Logger::Get().Info(fmt::format("Галерея: фото перемещено в избранное — {}", StrHelper::UTF16ToUTF8(target.native())));
	return true;
}

// Delete: файл текущей страницы уходит в корзину (FOF_ALLOWUNDO — случайное удаление
// отменяется проводником); Insert (toFavorites): файл перемещается в папку избранного. Дальше одинаково:
// плейлист сжимается на него, показ продолжается следующим фото; на последней странице — сдвиг назад;
// альбом опустел — показ останавливаем.
void GalleryService::_DeleteCurrentPhoto(bool toFavorites) {
	if (_deleting) return;
	_CancelPendingAuto(true);
	_deleting = true;
	// SHFileOperationW разворачивает модальный насос сообщений: LL-хуки и таймер
	// живы и реентерили бы навигацию/удаление, сдвигая _index под внешним erase
	// (стирание не того файла, а при опустевшем плейлисте — erase за end()).
	const auto clearDeleting = wil::scope_exit([this] { _deleting = false; });
	if (_playlist.empty()) return;
	const std::wstring path = _playlist[_index];

	if (toFavorites) {
		if (!MoveToFavorites(path)) return;
	} else {
		// SHFileOperationW хочет список путей, удвоенно-нулевой терминатор
		std::wstring from = path;
		from.push_back(L'\0');
		SHFILEOPSTRUCTW op{  // не const: SHFileOperationW пишет fAnyOperationsAborted
			.wFunc = FO_DELETE,
			.pFrom = from.c_str(),
			.fFlags = FOF_ALLOWUNDO | FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI,
		};
		if (const int rc = SHFileOperationW(&op); rc != 0 || op.fAnyOperationsAborted) {
			Logger::Get().Warn(fmt::format(
				"Галерея: файл не удалён (код {}), показ не изменился", rc));
			return;
		}
	}

	// Страховка на будущее: LL-хуки и таймер живут на этом потоке и во время
	// модального насоса могли сдвинуть _index/плейлист — стираем именно свой файл,
	// а не позицию; если состояние пропало (внешний Stop) — выходим без erase за end()
	if (!_running) {
		return;
	}
	const auto it = std::find(_playlist.begin(), _playlist.end(), path);
	if (it == _playlist.end()) {
		return;
	}
	if (!toFavorites) {
		Logger::Get().Info(fmt::format("Галерея: файл удалён в корзину — {}", StrHelper::UTF16ToUTF8(path)));
	}
	_playlist.erase(it);
	// Удалённый путь больше не придёт из досчёта как новый
	_knownPaths.erase(path);
	if (const auto next = PhotoIndexAfterDelete(_index, _playlist.size() + 1)) {
		_index = *next;
		_ShowCurrent();
		_ResetAutoTimer();
	} else {
		Logger::Get().Info("Галерея: альбом пуст после удаления — останавливаем показ");
		Stop();
	}

	if (HWND scalingWindow = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME)) {
		// тосты показа ставим в правый нижний угол: по центру они ложились на саму
		// фотографию («тултип посреди картинки»), строка состояния - ниже этой полосы
		ToastService::Get().ShowMessageOnWindow({},
			_ResourceString(toFavorites ? L"Gallery_FavoriteToast" : L"Gallery_DeletedToast"),
			scalingWindow, std::chrono::seconds(2), true);
	}
}

// Контекстное меню: апскейлеры (оригинал профиля сверху - то, с чем запускали сессию, ниже доступные
// способы), затем пауза, удаление и выход. Системное меню даёт мышь и клавиатуру само. Выбор применяется
// после закрытия меню.
void GalleryService::_SaveCurrentAs(HWND owner) {
	if (_playlist.empty()) return;
	_CancelPendingAuto(true);
	const std::wstring source = _playlist[_index];
	com_ptr<IFileSaveDialog> dialog = try_create_instance<IFileSaveDialog>(CLSID_FileSaveDialog);
	if (!dialog) {
		Logger::Get().Error("Галерея: диалог сохранения не создан");
		return;
	}
	const std::wstring filterName = _ResourceString(L"Gallery_SaveAs_Filter");
	const COMDLG_FILTERSPEC filter{ filterName.c_str(), L"*.png" };
	dialog->SetFileTypes(1, &filter);
	dialog->SetDefaultExtension(L"png");
	dialog->SetOptions(FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
	const std::filesystem::path sourcePath(source);
	dialog->SetFileName((sourcePath.stem().native() + L"_upscaled.png").c_str());
	com_ptr<IShellItem> folder;
	if (SUCCEEDED(SHCreateItemFromParsingName(sourcePath.parent_path().c_str(), nullptr, IID_PPV_ARGS(folder.put())))) {
		dialog->SetFolder(folder.get());
	}

	// Пока диалог открыт, хуки галереи пропускают ввод (как при открытом меню)
	_menuOpen = true;
	const HRESULT shown = dialog->Show(owner);
	_menuOpen = false;
	if (FAILED(shown)) return;  // отмена - тоже FAILED (ERROR_CANCELLED)

	com_ptr<IShellItem> item;
	wil::unique_cotaskmem_string path;
	if (FAILED(dialog->GetResult(item.put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, path.put()))) {
		Logger::Get().Error("Галерея: путь сохранения не получен");
		return;
	}
	Logger::Get().Info(fmt::format("Галерея: «Сохранить как» {}", StrHelper::UTF16ToUTF8(path.get())));
	ScalingService::Get().SavePhotoUpscaled(path.get(), source);
}

void GalleryService::_CopyCurrentUpscaled() {
	if (_playlist.empty()) return;
	_CancelPendingAuto(true);
	ScalingService::Get().CopyPhotoUpscaled(_playlist[_index]);
}

void GalleryService::_CopyCurrentOriginal() {
	if (_playlist.empty()) return;
	_CancelPendingAuto(true);
	ScalingService::Get().CopyPhotoOriginal(_playlist[_index]);
}

void GalleryService::_ShowContextMenu(POINT screenPoint, bool atCursor) {
	using namespace gallery_menu;
	if (_apiSession) return;
	if (!_running || _menuOpen) return;
	_CancelPendingAuto(true);
	const HWND stage = Win32Helper::FindOwnWindow(ScalingService::PHOTO_STAGE_CLASS_NAME);
	if (!stage) return;

	wil::unique_hmenu menu(CreatePopupMenu());
	if (!menu) {
		Logger::Get().Win32Error("Меню галереи не создано");
		return;
	}
	if (_EnsureUpscalerSnapshot()) {
		AppendMenuW(menu.get(), MF_STRING | MF_DISABLED, 0, _ResourceString(L"Gallery_PickerHeader").c_str());
		AppendMenuW(menu.get(), MF_STRING, ID_UPSCALER_BASE, UpscalerDisplayName(_originalFirst[0].name).c_str());
		for (size_t i = 0; i < _upscalerCycle.size(); ++i) {
			AppendMenuW(menu.get(), MF_STRING, ID_UPSCALER_BASE + 1 + static_cast<UINT>(i),
				UpscalerDisplayName(_upscalerCycle[i]).c_str());
		}
		CheckMenuRadioItem(menu.get(), ID_UPSCALER_BASE, ID_UPSCALER_BASE + static_cast<UINT>(_upscalerCycle.size()),
			ID_UPSCALER_BASE + static_cast<UINT>(_cyclePos + 1), MF_BYCOMMAND);
		AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
	}
	// Быстрый переход между соседними альбомами (дети родителя текущей папки)
	const std::vector<std::wstring> siblingFolders = ListSiblingFolders(_folder, 40);
	if (!siblingFolders.empty()) {
		if (HMENU jumpMenu = CreatePopupMenu()) {
			UINT checkedId = 0;
			for (size_t i = 0; i < siblingFolders.size(); ++i) {
				const UINT id = ID_FOLDER_BASE + static_cast<UINT>(i);
				AppendMenuW(jumpMenu, MF_STRING, id, fs::path(siblingFolders[i]).filename().c_str());
				std::error_code eq;
				if (fs::equivalent(siblingFolders[i], _folder, eq) && !eq) {
					checkedId = id;
				}
			}
			if (checkedId) {
				CheckMenuRadioItem(jumpMenu, ID_FOLDER_BASE,
					ID_FOLDER_BASE + static_cast<UINT>(siblingFolders.size()) - 1,
					checkedId, MF_BYCOMMAND);
			}
			AppendMenuW(menu.get(), MF_POPUP, reinterpret_cast<UINT_PTR>(jumpMenu),
				_ResourceString(L"Gallery_Menu_JumpFolder").c_str());
			AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
		}
	}
	AppendMenuW(menu.get(), MF_STRING, ID_SETTINGS, _ResourceString(L"Gallery_Menu_Settings").c_str());
	AppendMenuW(menu.get(), MF_STRING, ID_SAVE_AS, _ResourceString(L"Gallery_Menu_SaveAs").c_str());
	AppendMenuW(menu.get(), MF_STRING, ID_COPY_UPSCALED, _ResourceString(L"Gallery_Menu_CopyUpscaled").c_str());
	AppendMenuW(menu.get(), MF_STRING, ID_COPY_ORIGINAL, _ResourceString(L"Gallery_Menu_CopyOriginal").c_str());
	AppendMenuW(menu.get(), MF_STRING, ID_FAVORITE, _ResourceString(L"Gallery_Menu_Favorite").c_str());
	AppendMenuW(menu.get(), MF_STRING, ID_DELETE, _ResourceString(L"Gallery_Menu_Delete").c_str());
	AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
	AppendMenuW(menu.get(), MF_STRING, ID_STOP, _ResourceString(L"Gallery_Menu_Stop").c_str());

	// Окно-владелец обязано быть на переднем плане, иначе меню не закрывается кликом мимо
	_menuOpen = true;
	// Захват курсора Magpie держит реальный курсор в координатах источника - клик мышью не попадал в пункты меню.
	// На время меню курсор отпускается; поток окна масштабирования применяет это асинхронно, поэтому ждём его
	// и ставим меню у настоящего курсора (у Num6 точка - центр кадра)
	ScalingService::Get().SetPhotoMenuOpen(true);
	const auto releaseCursor = wil::scope_exit([] { ScalingService::Get().SetPhotoMenuOpen(false); });
	Sleep(50);
	if (atCursor) GetCursorPos(&screenPoint);
	SetForegroundWindow(stage);
	const UINT command = static_cast<UINT>(TrackPopupMenuEx(menu.get(),
		TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN,
		screenPoint.x, screenPoint.y, stage, nullptr));
	PostMessageW(stage, WM_NULL, 0, 0);
	_menuOpen = false;
	Logger::Get().Info(fmt::format("Галерея: меню закрыто, command={}", command));

	if (!_running) return;  // показ могли остановить, пока меню было открыто
	if (command >= ID_UPSCALER_BASE && command < ID_UPSCALER_END) {
		_ApplyUpscaler(static_cast<int>(command - ID_UPSCALER_BASE) - 1);
	} else if (command >= ID_FOLDER_BASE && command < ID_FOLDER_END) {
		const size_t folderIndex = command - ID_FOLDER_BASE;
		if (folderIndex < siblingFolders.size()) {
			_SwitchAlbumTo(siblingFolders[folderIndex]);
		}
	} else if (command == ID_SETTINGS) {
		_ShowSettingsDialog(false);
	} else if (command == ID_SAVE_AS) {
		_SaveCurrentAs(stage);
	} else if (command == ID_COPY_UPSCALED) {
		_CopyCurrentUpscaled();
	} else if (command == ID_COPY_ORIGINAL) {
		_CopyCurrentOriginal();
	} else if (command == ID_FAVORITE) {
		_DeleteCurrentPhoto(true);
	} else if (command == ID_DELETE) {
		_DeleteCurrentPhoto();
	} else if (command == ID_STOP) {
		Stop();
	}

	// Меню закрыто: отложенный на старте выбор можно применить (если его не отменил
	// явный выбор выше)
	_TryApplyPendingUpscaler();
}

// --- Модальное окно настроек слайдшоу и ввода страницы ----------------------
// XAML-диалог главной страницы оказался бы под окном фото (оно topmost), поэтому
// окно своё, на Win32: ручная раскладка, DPI через MulDiv, явные Enter/Esc.
namespace gallery_settings {

constexpr const wchar_t* CLASS_NAME = L"GMagpie_GallerySettings";
constexpr int IDC_INTERVAL_EDIT = 1001;
constexpr int IDC_PAGE_EDIT = 1002;
constexpr int IDC_PAUSED_CHECK = 1003;
constexpr int IDC_HEAP_CHECK = 1005;

// Тёмная палитра окон галереи: они лежат поверх фото, светлая системная тема
// здесь всегда инородна. Кисти живут до конца процесса (окно одно за раз).
constexpr COLORREF DARK_BG = RGB(32, 32, 32);
constexpr COLORREF DARK_FG = RGB(235, 235, 235);
constexpr COLORREF DARK_EDIT = RGB(45, 45, 45);
constexpr COLORREF DARK_BUTTON = RGB(55, 55, 55);
constexpr COLORREF ACCENT = RGB(0, 120, 215);

HBRUSH BackgroundBrush() {
	static HBRUSH brush = CreateSolidBrush(DARK_BG);
	return brush;
}

HBRUSH EditBrush() {
	static HBRUSH brush = CreateSolidBrush(DARK_EDIT);
	return brush;
}

// Всё, что нужно окну на время его жизни; заполняется до создания окна,
// результаты читаются после выхода из цикла сообщений.
struct State {
	bool pageMode = false;
	size_t total = 0;
	HWND hwnd = nullptr;
	HWND intervalLabel = nullptr;
	HWND intervalEdit = nullptr;
	HWND pausedCheck = nullptr;
	HWND heapCheck = nullptr;
	HWND pageLabel = nullptr;
	HWND pageEdit = nullptr;
	HWND okButton = nullptr;
	HWND cancelButton = nullptr;
	HFONT font = nullptr;
	int dpi = 96;
	bool done = false;
	bool ok = false;
	double interval = 0;
	bool paused = false;
	bool heapChecks = false;
	size_t page = 0;
};

int Px(int dpi, int dip) noexcept {
	return MulDiv(dip, dpi, 96);
}

HFONT CreateDialogFont(int dpi) {
	return CreateFontW(-Px(dpi, 13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
		DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
}

void LayoutChildren(State& s) {
	RECT rc{};
	GetClientRect(s.hwnd, &rc);
	const int dpi = s.dpi;
	const int margin = Px(dpi, 16);
	const int row = Px(dpi, 24);
	const int gap = Px(dpi, 8);
	const int labelW = Px(dpi, 110);
	int y = margin;
	if (s.pageMode) {
		MoveWindow(s.pageLabel, margin, y + Px(dpi, 3), labelW, row, TRUE);
		MoveWindow(s.pageEdit, margin + labelW + gap, y, Px(dpi, 90), row, TRUE);
		y += row + gap;
	} else {
		MoveWindow(s.intervalLabel, margin, y + Px(dpi, 3), labelW, row, TRUE);
		MoveWindow(s.intervalEdit, margin + labelW + gap, y, Px(dpi, 90), row, TRUE);
		y += row + gap;
		MoveWindow(s.pausedCheck, margin, y, Px(dpi, 220), row, TRUE);
		y += row + gap;
		MoveWindow(s.heapCheck, margin, y, Px(dpi, 340), row, TRUE);
		y += row + gap;
	}
	const int buttonW = Px(dpi, 80);
	const int buttonH = Px(dpi, 26);
	MoveWindow(s.okButton, rc.right - margin - buttonW * 2 - gap, y, buttonW, buttonH, TRUE);
	MoveWindow(s.cancelButton, rc.right - margin - buttonW, y, buttonW, buttonH, TRUE);
}

HWND CreateControl(const wchar_t* cls, const std::wstring& text, DWORD style, DWORD exStyle,
	int id, State& s) {
	HWND hwnd = CreateWindowExW(exStyle, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style,
		0, 0, 0, 0, s.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
		GetModuleHandle(nullptr), nullptr);
	if (hwnd && s.font) {
		SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(s.font), TRUE);
	}
	return hwnd;
}

void RejectInput(HWND edit) {
	MessageBeep(MB_ICONWARNING);
	SendMessageW(edit, EM_SETSEL, 0, -1);
	SetFocus(edit);
}

// После пересоздания шрифта (смена DPI) контролы должны получить новый
void ApplyFont(State& s) {
	for (HWND hwnd : { s.intervalLabel, s.intervalEdit, s.pausedCheck, s.heapCheck,
		s.pageLabel, s.pageEdit, s.okButton, s.cancelButton }) {
		if (hwnd) {
			SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(s.font), TRUE);
		}
	}
}

// Текст без DrawTextW: проект собирается с NODRAWTEXT (см. Common.Post.props)
void DrawAlignedText(HDC dc, std::wstring_view text, const RECT& rc, bool centered) {
	SIZE size{};
	if (!GetTextExtentPoint32W(dc, text.data(), static_cast<int>(text.size()), &size)) return;
	const int x = centered ? rc.left + ((rc.right - rc.left) - size.cx) / 2 : rc.left;
	const int y = rc.top + ((rc.bottom - rc.top) - size.cy) / 2;
	TextOutW(dc, x, y, text.data(), static_cast<int>(text.size()));
}

// Чекбокс рисуется сами: системный на тёмном фоне даёт светлую плашку
void DrawCheckbox(const DRAWITEMSTRUCT& item, bool checked, std::wstring_view text) {
	HDC dc = item.hDC;
	FillRect(dc, &item.rcItem, BackgroundBrush());
	const int dpi = GetDpiForWindow(item.hwndItem);
	const int box = Px(dpi, 14);
	RECT boxRect{
		item.rcItem.left,
		item.rcItem.top + ((item.rcItem.bottom - item.rcItem.top) - box) / 2,
		item.rcItem.left + box,
		0
	};
	boxRect.bottom = boxRect.top + box;
	if (checked) {
		HBRUSH fill = CreateSolidBrush(ACCENT);
		FillRect(dc, &boxRect, fill);
		DeleteObject(fill);
	}
	HBRUSH border = CreateSolidBrush(checked ? ACCENT : RGB(140, 140, 140));
	FrameRect(dc, &boxRect, border);
	DeleteObject(border);
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, DARK_FG);
	RECT textRect = item.rcItem;
	textRect.left = boxRect.right + Px(dpi, 8);
	DrawAlignedText(dc, text, textRect, false);
	if (item.itemState & ODS_FOCUS) {
		DrawFocusRect(dc, &textRect);
	}
}

// Кнопка тоже своя: default (OK) - акцентная, остальные - тёмные с рамкой
void DrawButton(const DRAWITEMSTRUCT& item, std::wstring_view text, bool isDefault) {
	HDC dc = item.hDC;
	const bool pressed = (item.itemState & ODS_SELECTED) != 0;
	COLORREF fill = isDefault ? ACCENT : DARK_BUTTON;
	if (pressed) {
		fill = isDefault ? RGB(0, 90, 170) : RGB(35, 35, 35);
	}
	HBRUSH brush = CreateSolidBrush(fill);
	FillRect(dc, &item.rcItem, brush);
	DeleteObject(brush);
	if (!isDefault) {
		HBRUSH border = CreateSolidBrush(RGB(90, 90, 90));
		FrameRect(dc, &item.rcItem, border);
		DeleteObject(border);
	}
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, DARK_FG);
	DrawAlignedText(dc, text, item.rcItem, true);
	if (item.itemState & ODS_FOCUS) {
		DrawFocusRect(dc, &item.rcItem);
	}
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	auto* state = reinterpret_cast<State*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
	switch (msg) {
	case WM_CREATE:
	{
		state = static_cast<State*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
		SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
		state->hwnd = hWnd;
		state->dpi = GetDpiForWindow(GetWindow(hWnd, GW_OWNER));
		if (!state->dpi) state->dpi = 96;
		state->font = CreateDialogFont(state->dpi);
		// Тёмный заголовок окна: атрибут 20 в новых сборках Windows, 19 в старых
		const BOOL darkTitle = TRUE;
		if (FAILED(DwmSetWindowAttribute(hWnd, 20, &darkTitle, sizeof(darkTitle)))) {
			DwmSetWindowAttribute(hWnd, 19, &darkTitle, sizeof(darkTitle));
		}
		if (state->pageMode) {
			state->pageLabel = CreateControl(L"STATIC", _ResourceString(L"Gallery_CounterEdit_Label"),
				SS_LEFT, 0, 0, *state);
			state->pageEdit = CreateControl(L"EDIT", std::to_wstring(state->page + 1),
				WS_TABSTOP | ES_AUTOHSCROLL | ES_NUMBER, WS_EX_CLIENTEDGE, IDC_PAGE_EDIT, *state);
		} else {
			state->intervalLabel = CreateControl(L"STATIC", _ResourceString(L"Gallery_Settings_Interval"),
				SS_LEFT, 0, 0, *state);
			wchar_t intervalText[64]{};
			swprintf_s(intervalText, L"%g", state->interval);
			state->intervalEdit = CreateControl(L"EDIT", intervalText,
				WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_INTERVAL_EDIT, *state);
			// Своя отрисовка: системный чекбокс на тёмном фоне даёт светлую плашку
			state->pausedCheck = CreateControl(L"BUTTON", _ResourceString(L"Gallery_Settings_Paused"),
				BS_OWNERDRAW | WS_TABSTOP, 0, IDC_PAUSED_CHECK, *state);
			state->heapCheck = CreateControl(L"BUTTON", _ResourceString(L"Gallery_Settings_HeapChecks"),
				BS_OWNERDRAW | WS_TABSTOP, 0, IDC_HEAP_CHECK, *state);
		}
		state->okButton = CreateControl(L"BUTTON", _ResourceString(L"Gallery_Settings_OK"),
			BS_OWNERDRAW | WS_TABSTOP, 0, IDOK, *state);
		state->cancelButton = CreateControl(L"BUTTON", _ResourceString(L"Gallery_Settings_Cancel"),
			BS_OWNERDRAW | WS_TABSTOP, 0, IDCANCEL, *state);
		LayoutChildren(*state);
		return 0;
	}
	case WM_COMMAND:
		if (!state) return 0;
		switch (LOWORD(wParam)) {
		case IDC_PAUSED_CHECK:
			if (HIWORD(wParam) == BN_CLICKED) {
				state->paused = !state->paused;
				InvalidateRect(state->pausedCheck, nullptr, TRUE);
			}
			return 0;
		case IDC_HEAP_CHECK:
			if (HIWORD(wParam) == BN_CLICKED) {
				state->heapChecks = !state->heapChecks;
				InvalidateRect(state->heapCheck, nullptr, TRUE);
			}
			return 0;
		case IDOK:
		{
			wchar_t buffer[64]{};
			if (state->pageMode) {
				GetWindowTextW(state->pageEdit, buffer, 64);
				const auto page = PhotoPageFromText(buffer, state->total);
				if (!page) {
					RejectInput(state->pageEdit);
					return 0;
				}
				state->page = *page;
			} else {
				GetWindowTextW(state->intervalEdit, buffer, 64);
				const auto interval = ParseGalleryInterval(buffer);
				if (!interval) {
					RejectInput(state->intervalEdit);
					return 0;
				}
				state->interval = NormalizeGalleryInterval(*interval);
			}
			state->ok = true;
			DestroyWindow(hWnd);
			return 0;
		}
		case IDCANCEL:
			DestroyWindow(hWnd);
			return 0;
		}
		return 0;
	case WM_CLOSE:
		DestroyWindow(hWnd);
		return 0;
	case WM_DESTROY:
		if (state) state->done = true;
		return 0;
	case WM_DPICHANGED:
		if (!state) break;
		state->dpi = HIWORD(wParam);
		if (HFONT oldFont = state->font) {
			state->font = CreateDialogFont(state->dpi);
			ApplyFont(*state);
			DeleteObject(oldFont);
		}
		if (const RECT* suggested = reinterpret_cast<const RECT*>(lParam)) {
			SetWindowPos(hWnd, nullptr, suggested->left, suggested->top,
				suggested->right - suggested->left, suggested->bottom - suggested->top,
				SWP_NOZORDER | SWP_NOACTIVATE);
		}
		LayoutChildren(*state);
		return 0;
	case WM_DRAWITEM:
	{
		const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
		if (!state || !item) break;
		wchar_t label[128]{};
		GetWindowTextW(item->hwndItem, label, 128);
		if (item->CtlID == IDC_PAUSED_CHECK) {
			DrawCheckbox(*item, state->paused, label);
		} else if (item->CtlID == IDC_HEAP_CHECK) {
			DrawCheckbox(*item, state->heapChecks, label);
		} else {
			DrawButton(*item, label, item->CtlID == IDOK);
		}
		return TRUE;
	}
	case WM_CTLCOLORSTATIC:
	{
		HDC dc = reinterpret_cast<HDC>(wParam);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, DARK_FG);
		SetBkColor(dc, DARK_BG);
		return reinterpret_cast<LRESULT>(BackgroundBrush());
	}
	case WM_CTLCOLOREDIT:
	{
		HDC dc = reinterpret_cast<HDC>(wParam);
		SetTextColor(dc, DARK_FG);
		SetBkColor(dc, DARK_EDIT);
		return reinterpret_cast<LRESULT>(EditBrush());
	}
	case WM_CTLCOLORBTN:
		return reinterpret_cast<LRESULT>(BackgroundBrush());
	}
	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

} // namespace gallery_settings

void GalleryService::_ShowSettingsDialog(bool pageMode) {
	using namespace gallery_settings;
	if (_settingsOpen) return;
	_CancelPendingAuto(true);
	HWND owner = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME);
	if (!owner || !IsWindowVisible(owner)) {
		owner = Win32Helper::FindOwnWindow(ScalingService::PHOTO_STAGE_CLASS_NAME);
	}
	if (!owner) return;

	Logger::Get().Info(fmt::format("Галерея: окно {} открыто", pageMode ? "ввода страницы" : "настроек"));
	_RecordBreadcrumb(BreadcrumbOp::Settings, {});
	static std::once_flag s_classOnce;
	std::call_once(s_classOnce, [] {
		WNDCLASSEXW wc{ .cbSize = sizeof(wc) };
		wc.lpfnWndProc = WndProc;
		wc.hInstance = GetModuleHandle(nullptr);
		wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		wc.lpszClassName = CLASS_NAME;
		wc.hbrBackground = BackgroundBrush();
		if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
			Logger::Get().Win32Error("Регистрация класса окна настроек галереи не удалась");
		}
	});

	_settingsOpen = true;
	// Сессия, которой принадлежит диалог: после остановки и нового запуска
	// (вложенный цикл успевает их обработать) старые значения не применяются
	const uint32_t runSerial = _runSerial;
	bool openOnExit = true;
	auto clearOpen = wil::scope_exit([this, &openOnExit] {
		if (openOnExit) _settingsOpen = false;
	});
	// На время окна: автолистание и наведение стоят, ввод принадлежит окну
	if (_autoTimer) _autoTimer.Stop();
	if (_hoverTimer) _hoverTimer.Stop();
	_hoverActive = false;
	if (_hoverHighlighted) {
		_hoverHighlighted = false;
		gallery_status::SetHighlight(false);
	}

	State state;
	state.pageMode = pageMode;
	state.total = _playlist.size();
	state.interval = _intervalSeconds;
	state.paused = _paused;
	state.heapChecks = AppSettings::Get().GalleryHeapChecks();
	state.page = _index;

	const int dpi = GetDpiForWindow(owner);
	const int width = Px(dpi, 400);
	const int height = Px(dpi, pageMode ? 150 : 210);
	RECT ownerRect{};
	GetWindowRect(owner, &ownerRect);
	const int x = ownerRect.left + ((ownerRect.right - ownerRect.left) - width) / 2;
	const int y = ownerRect.top + ((ownerRect.bottom - ownerRect.top) - height) / 2;

	const HWND stage = Win32Helper::FindOwnWindow(ScalingService::PHOTO_STAGE_CLASS_NAME);
	// Окно вывода topmost: если владелец - он, блокируем и сцену фото, иначе она
	// осталась бы активной под диалогом. Если владелец - сама сцена, второй раз не трогаем.
	const bool ownerIsOutput = stage && owner != stage;
	if (ownerIsOutput) EnableWindow(stage, FALSE);
	EnableWindow(owner, FALSE);
	auto restoreOwner = wil::scope_exit([owner, stage, ownerIsOutput] {
		if (IsWindow(owner)) EnableWindow(owner, TRUE);
		if (ownerIsOutput && stage && IsWindow(stage)) EnableWindow(stage, TRUE);
	});

	const std::wstring title = _ResourceString(
		pageMode ? L"Gallery_CounterEdit_Title" : L"Gallery_Settings_Title");
	HWND dialog = CreateWindowExW(WS_EX_TOPMOST | WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT,
		CLASS_NAME, title.c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU,
		x, y, width, height, owner, nullptr, GetModuleHandle(nullptr), &state);
	if (!dialog) {
		Logger::Get().Win32Error("Галерея: окно настроек не создано");
		_ResetAutoTimer();
		return;
	}
	_settingsDialog = dialog;
	ShowWindow(dialog, SW_SHOW);
	// Окно должно получить клавиатуру: владелец мог быть не на переднем плане
	SetForegroundWindow(dialog);
	SetFocus(pageMode ? state.pageEdit : state.intervalEdit);
	if (pageMode) {
		SendMessageW(state.pageEdit, EM_SETSEL, 0, -1);
	}

	MSG msg{};
	bool quit = false;
	while (!state.done && !quit) {
		const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
		if (got <= 0) {
			// WM_QUIT не глотаем: приложение должно завершиться и после вложенного цикла
			if (got == 0) PostQuitMessage(static_cast<int>(msg.wParam));
			quit = true;
			break;
		}
		const bool keyToDialog = msg.message == WM_KEYDOWN &&
			(msg.hwnd == dialog || IsChild(dialog, msg.hwnd));
		if (keyToDialog && msg.wParam == VK_RETURN) {
			// Enter - по кнопке в фокусе: Tab на «Отмену» должен отменять, а не применять
			const HWND focus = GetFocus();
			const int id = focus && GetDlgCtrlID(focus) == IDCANCEL ? IDCANCEL : IDOK;
			SendMessageW(dialog, WM_COMMAND, id, 0);
			continue;
		}
		if (keyToDialog && msg.wParam == VK_ESCAPE) {
			SendMessageW(dialog, WM_COMMAND, IDCANCEL, 0);
			continue;
		}
		if (!IsDialogMessageW(dialog, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
	if (IsWindow(dialog)) {
		DestroyWindow(dialog);
	}
	_settingsDialog = nullptr;
	if (state.font) {
		DeleteObject(state.font);
	}

	// Применяем только если показ ещё жив и это та же сессия: вложенный цикл мог
	// обработать остановку и новый запуск
	if (_running && _runSerial == runSerial) {
		if (state.ok && pageMode) {
			_GoToPage(state.page);
		} else if (state.ok) {
			const bool intervalChanged = state.interval != _intervalSeconds;
			const bool pauseChanged = state.paused != _paused;
			_SetHeapChecks(state.heapChecks);
			if (intervalChanged) _ApplyInterval(state.interval);
			if (pauseChanged) _SetPaused(state.paused);
			if (!intervalChanged && !pauseChanged) _ResetAutoTimer();
		} else {
			_ResetAutoTimer();
		}
	}

	// Сначала снимаем флаг, иначе отложенный OpenFile отложился бы снова
	openOnExit = false;
	_settingsOpen = false;
	// Окно закрыто: отложенный на старте выбор применяем ДО открытия файла -
	// иначе OpenFile успел бы запустить новую сессию, к которой выбор уже не относится
	_TryApplyPendingUpscaler();
	if (_pendingOpenFile) {
		std::optional<std::wstring> file = std::move(_pendingOpenFile);
		_pendingOpenFile.reset();
		// Заявка из диалога прошлой сессии новой галерее не адресована
		if (_runSerial == runSerial) {
			OpenFile(std::move(*file));
		}
	}
	Logger::Get().Info("Галерея: окно настроек закрыто");
}

void GalleryService::_OpenPageInput() {
	Logger::Get().Info(fmt::format("Галерея: клик по счётчику, запрос ввода страницы (running={}, settingsOpen={})",
		_running, _settingsOpen));
	// Флаг запроса снимается на всех путях: guard, отказ создания окна, закрытие
	const auto clearRequested = wil::scope_exit([this] { _settingsOpenRequested = false; });
	if (!_running || _settingsOpen) return;
	_ShowSettingsDialog(true);
}

void GalleryService::_GoToPage(size_t page) {
	if (_playlist.empty()) return;
	const size_t previous = _index;
	_index = std::min(page, _playlist.size() - 1);
	_userNavigated = true;
	_stepDirection = _index >= previous ? 1 : -1;
	if (const auto next = NextDecodableIndex(_index, _playlist.size(), 5,
		[this](size_t i) { return IsDecodablePhotoFile(_playlist[i]); })) {
		_index = *next;
		_ShowCurrent();
		_ResetAutoTimer();
		return;
	}
	// Ни один из кандидатов не читается: остаёмся на прежней странице
	_index = previous;
	if (HWND scalingWindow = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME)) {
		ToastService::Get().ShowMessageOnWindow({}, _ResourceString(L"Gallery_UnreadablePageToast"),
			scalingWindow, std::chrono::seconds(2), true);
	}
	_ResetAutoTimer();
}

void GalleryService::_Cleanup() noexcept {
	// Подготовка следующей страницы не переживает сессию; запрашивать заново нечего
	_CancelPendingAuto(false);
	// Состояние прошлой сессии сохраняем до того, как всё сброшено; в Scanning
	// прогресса ещё нет и перезаписывать прошлую сохранённую страницу нечем
	const bool wasShowing = _running && _startState == StartState::Showing;
	if (wasShowing) {
		_PersistSession(true);
	}
	try {
		if (_mergeTimer) {
			_mergeTimer.Stop();
			_mergeTimer = nullptr;
		}
		_scan.reset();
		gallery_status::Hide();
		_keyboardHook.reset();
		_mouseHook.reset();
		if (_autoTimer) {
			_autoTimer.Stop();
			_autoTimer = nullptr;
		}
		if (_hoverTimer) {
			_hoverTimer.Stop();
			_hoverTimer = nullptr;
		}
		if (_statusRetryTimer) {
			_statusRetryTimer.Stop();
			_statusRetryTimer = nullptr;
		}
		_scalingChangedRevoker.Revoke();
		_StopHeapChecks();
	} catch (...) {
		Logger::Get().Error("Галерея: ошибка при остановке");
	}
	// Открытое модальное окно закрываем: его вложенный цикл продолжает жить
	if (_settingsDialog) {
		PostMessageW(_settingsDialog, WM_CLOSE, 0, 0);
		_settingsDialog = nullptr;
	}
	_settingsOpen = false;
	_settingsOpenRequested = false;
	_pendingOpenFile.reset();
	_hoverActive = false;
	_hoverHighlighted = false;
	_playlist.clear();
	_originalFirst.clear();
	_upscalerCycle.clear();
	_startState = StartState::Idle;
	_running = false;
	_photoSessionStarted = false;
	_pendingResumeIndex = 0;
	_userNavigated = false;
	_openFile.clear();
	_knownPaths.clear();
	_startScalingModeIdx = -1;
	_lastMergeProgressTick = 0;
	_paused = false;
	_index = 0;
	_intervalSeconds = 0;
	_cyclePos = -2;
	_pendingUpscaler = false;
	_wheelAccum = 0;
	_lastPersistTick = 0;
	_stepDirection = 1;
	_upscaleWaitedTicks = 0;
	_autoSkipCount = 0;
	_folder.clear();
		// Clipboard/API-сессия: выходной файл удалит Stop() после остановки
		// фото-сессии — здесь только переносим путь и снимаем флаг подавления сохранения
		if (_clipboardSession || _apiSession) {
			_clipboardPendingDelete = _clipboardFile;
		}
	_clipboardFile.clear();
	_clipboardSession = false;
	// главная страница больше не должна показывать прогресс показа
	try {
		ProgressChanged.Invoke(0, 0);
	} catch (...) {
		// _Cleanup — noexcept, исключение подписчика здесь означало бы terminate
		Logger::Get().Error("Подписчик ProgressChanged бросил исключение при остановке галереи");
	}
}

// Что делает клавиша галереи — вся карта здесь (тип — в GalleryService.h), проверяется
// тестами на CPU. Список намеренно короткий: всё остальное (включая Esc в чужих
// приложениях) должно доставаться обычным программам.
static GalleryKeyAction DecideGalleryKey(unsigned vkCode) noexcept {
	switch (vkCode) {
	case VK_LEFT: case VK_UP:
		return GalleryKeyAction::PagePrev;
	case VK_RIGHT: case VK_DOWN:
		return GalleryKeyAction::PageNext;
	case VK_HOME:
		return GalleryKeyAction::First;
	case VK_END:
		return GalleryKeyAction::Last;
	case VK_SPACE:
		return GalleryKeyAction::TogglePause;
	case VK_NUMPAD6:
		return GalleryKeyAction::OpenMenu;
	case VK_DELETE:
		return GalleryKeyAction::DeletePhoto;
	case VK_INSERT:
		return GalleryKeyAction::FavoritePhoto;
	case VK_ESCAPE:
	case VK_F11:
		// F11 как Esc: пользователь ждёт от F11 (полноэкранный) выхода из просмотра, а «чужой»
		// полноэкранный во время показа недоступен в принципе — перехват ничего не отнимает
		return GalleryKeyAction::Stop;
	default:
		return GalleryKeyAction::PassThrough;
	}
}

LRESULT CALLBACK GalleryService::_KeyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
	auto& self = Get();
	// Пока открыто контекстное меню или модальное окно галереи, клавиши
	// (стрелки, Enter, Esc) принадлежат ему
	if (nCode >= 0 && self._running && !self._apiSession && !self._menuOpen && !self._settingsOpen &&
		(wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
		const auto action = DecideGalleryKey(((KBDLLHOOKSTRUCT*)lParam)->vkCode);
		// хоткеи принадлежат галерее только пока она в фокусе — иначе клавиши
		// (включая Esc) достаются обычным приложениям
		if (action != GalleryKeyAction::PassThrough && self._IsSessionForeground()) {
			// В хуке - только решение «наше» и проглатывание. Действие (удаление с модальным насосом,
			// остановка, тост, XAML-прогресс) - из очереди: дольше LowLevelHooksTimeout Windows снимает хук
			if (!App::Get().Dispatcher().TryEnqueue([action] { GalleryService::Get()._OnKeyAction(action); })) {
				Logger::Get().Warn("Галерея: клавиша не поставлена в очередь диспетчера");
			}
			return 1;
		}
	}
	return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK GalleryService::_MouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
	auto& self = Get();
	if (nCode >= 0 && self._running && !self._apiSession && !self._menuOpen && !self._settingsOpen) {
		// боковое колесо (наклон мыши) листает в те же стороны
		if (wParam == WM_MOUSEWHEEL || wParam == WM_MOUSEHWHEEL) {
			// В WH_MOUSE_LL данные приходят в MSLLHOOKSTRUCT, а не в wParam: величина
			// колеса — старшее слово mouseData (в wParam здесь просто код сообщения,
			// из-за GET_WHEEL_DELTA_WPARAM delta всегда был 0 и колесо молчало).
			const short delta = static_cast<short>(HIWORD(((MSLLHOOKSTRUCT*)lParam)->mouseData));
			if (delta != 0 && self._IsSessionForeground()) {
				// Листание - из очереди, как и клавиши (см. _KeyboardHookProc)
				if (!App::Get().Dispatcher().TryEnqueue([delta] { GalleryService::Get()._OnMouseWheel(delta); })) {
					Logger::Get().Warn("Галерея: колесо не поставлено в очередь диспетчера");
				}
				return 1;
			}
		} else if (wParam == WM_MOUSEMOVE) {
			// Наведение на счётчик: подсветка и открытие ввода страницы
			self._UpdateCounterHover(((MSLLHOOKSTRUCT*)lParam)->pt);
		} else if (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONUP) {
			// Ветка счётчика РАНЬШЕ возврата фокуса по клику в фото: счётчик лежит
			// внутри кадра, и иначе клик был бы съеден как «возврат фокуса».
			// Диалог из хука нельзя (LowLevelHooksTimeout) - только запрос в диспетчер.
			RECT counter{};
			const POINT pt = ((MSLLHOOKSTRUCT*)lParam)->pt;
			if (gallery_status::GetScreenRect(counter) && PtInRect(&counter, pt)) {
				if (wParam == WM_LBUTTONUP) {
					if (!self._IsSessionForeground()) self._TryFocusFromPhotoClick(pt);
					if (!self._settingsOpenRequested) {
						self._settingsOpenRequested = true;
						if (!App::Get().Dispatcher().TryEnqueue([] { GalleryService::Get()._OpenPageInput(); })) {
							self._settingsOpenRequested = false;
							// Редкий отказ очереди - единственный след, иначе клик пропадёт молча
							Logger::Get().Warn("Галерея: клик по счётчику не поставлен в очередь диспетчера");
						}
					}
				}
				return 1;
			}
		} else if (wParam == WM_LBUTTONDOWN) {
			// потеряв фокус, галерея недоступна для клавиш — клик по фото
			// возвращает её на передний план (окно click-through, само не активируется)
			// Открытое меню лежит поверх фото: его клик не «возврат фокуса», иначе пункт мышью не выбрать
			if (!self._IsSessionForeground() &&
				self._TryFocusFromPhotoClick(((MSLLHOOKSTRUCT*)lParam)->pt)) {
				return 1;
			}
		} else if ((wParam == WM_RBUTTONDOWN || wParam == WM_RBUTTONUP) &&
			self._IsClickOnPhoto(((MSLLHOOKSTRUCT*)lParam)->pt)) {
			// Правая кнопка открывает контекстное меню. Меню модальное, а LL-хуку нельзя блокироваться
			// (LowLevelHooksTimeout отключит хук), поэтому открываем его из очереди диспетчера.
			// Правый клик по фото вне фокуса тоже открывает меню: раньше он молча уходил окну под фото.
			// Только по фото, даже в фокусе: иначе правый клик на втором мониторе открывал меню галереи
			if (wParam == WM_RBUTTONUP) {
				const POINT pt = ((MSLLHOOKSTRUCT*)lParam)->pt;
				if (!self._IsSessionForeground()) self._TryFocusFromPhotoClick(pt);
				App::Get().Dispatcher().TryEnqueue([pt] { GalleryService::Get()._ShowContextMenu(pt, true); });
			}
			return 1;
		}
	}
	return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

// Ввод «наш», только когда галерея в фокусе. Само scaling-окно — WS_EX_NOACTIVATE и
// фокус держит невидимый PhotoStage, поэтому фокусным считается любое из этих окон и
// окно в их owner-цепочке
bool GalleryService::_IsSessionForeground() const noexcept {
	HWND fg = Win32Helper::GetRealForegroundWindow();
	if (!fg) return false;

	const HWND output = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME);
	const HWND stage = Win32Helper::FindOwnWindow(ScalingService::PHOTO_STAGE_CLASS_NAME);
	if (!output && !stage) return false;

	for (int depth = 0; fg && depth < 8; ++depth) {
		if (fg == output || fg == stage) return true;
		fg = GetWindow(fg, GW_OWNER);
	}
	return false;
}

// Верхнее ли окно `upper` окна `lower` в z-порядке (цепочка GW_HWNDPREV от upper).
static bool IsAboveInZOrder(HWND upper, HWND lower) noexcept {
	if (!upper || !lower || upper == lower) return false;
	for (HWND h = GetWindow(upper, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV)) {
		if (h == lower) return false;  // lower встретился выше upper - upper ниже
	}
	return true;
}

// Клик по фото (в т.ч. по «невидимым» окнам под ним — scaling-окно пропускает
// мышь насквозь) возвращает галерее фокус. Клики по own-окнам приложения и по
// поверх лежащим topmost окнам (always-on-top панели, трей) не трогаем
bool GalleryService::_TryFocusFromPhotoClick(POINT pt) noexcept {
	if (!_IsClickOnPhoto(pt)) return false;
	_BringPhotoToForeground();
	return true;
}

// Поднять сцену фото на передний план, не вырывая фокус у другой программы
void GalleryService::_BringPhotoToForeground() noexcept {
	const HWND stage = Win32Helper::FindOwnWindow(ScalingService::PHOTO_STAGE_CLASS_NAME);
	if (!stage) return;
	const HWND foreground = Win32Helper::GetRealForegroundWindow();
	if (foreground == stage) return;

	// SetForegroundWindow чужого окна верхнего плана почти всегда отклоняется —
	// временно присоединяем вход потока того окна к нашему (классический Win32-приём)
	if (foreground) {
		if (const DWORD fgThread = GetWindowThreadProcessId(foreground, nullptr);
			fgThread && fgThread != GetCurrentThreadId()) {
			if (AttachThreadInput(fgThread, GetCurrentThreadId(), TRUE)) {
				SetForegroundWindow(stage);
				AttachThreadInput(fgThread, GetCurrentThreadId(), FALSE);
				return;
			}
		}
	}
	SetForegroundWindow(stage);
}

// Показ стартовал: окно фото должно быть впереди, даже если главное окно GMagpie
// было активно. Активируем только фото-показ и только если пользователь не ушёл
// в другую программу за время запуска; строку состояния возвращаем над выводом.
void GalleryService::_OnScalingStarted() noexcept {
	if (_apiSession) return;
	if (!_running || _startState != StartState::Showing || !_photoSessionStarted) return;
	if (_menuOpen || _settingsOpen) return;

	if (HWND output = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME)) {
		SetWindowPos(output, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	const HWND foreground = Win32Helper::GetRealForegroundWindow();
	if (!_foregroundAtStart || foreground == _foregroundAtStart) {
		_BringPhotoToForeground();
	}
	// Подъём вывода мог опустить строку состояния: возвращаем её наверх последней
	if (HWND status = Win32Helper::FindOwnWindow(CommonSharedConstants::GALLERY_STATUS_WINDOW_CLASS_NAME)) {
		SetWindowPos(status, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
}

// Клик пришёлся на показ фото, а не на окно поверх него.
// Окна самого показа (вывод, сцена, строка состояния) - это фото; для всего
// остального решает реальный z-порядок: окно (чужое или наше, например главное
// окно GMagpie), лежащее ВЫШЕ показа, должно получить клик само.
bool GalleryService::_IsClickOnPhoto(POINT pt) const noexcept {
	const HWND output = Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME);
	if (!output || !IsWindowVisible(output)) return false;

	RECT rc;
	if (!GetWindowRect(output, &rc) || !PtInRect(&rc, pt)) return false;

	const HWND root = GetAncestor(WindowFromPoint(pt), GA_ROOT);
	if (!root) return true;
	const HWND stage = Win32Helper::FindOwnWindow(ScalingService::PHOTO_STAGE_CLASS_NAME);
	const HWND status = Win32Helper::FindOwnWindow(CommonSharedConstants::GALLERY_STATUS_WINDOW_CLASS_NAME);
	if (root == output || root == stage || root == status) return true;

	const bool above = IsAboveInZOrder(root, output);
	// Диагностика - задачей диспетчера: из LL-хука не пишем
	App::Get().Dispatcher().TryEnqueue([root, above] {
		Logger::Get().Info(fmt::format("Галерея: клик по окну 0x{:X} ({}), выше показа: {}",
			reinterpret_cast<uintptr_t>(root),
			StrHelper::UTF16ToUTF8(Win32Helper::GetWindowClassName(root)), above));
	});
	return !above;
}

// Переход на delta страниц с циклом через границы; направление запоминаем для
// предзагрузки, отсчёт автолистания сбрасываем — ручной ход всегда важнее таймера
void GalleryService::_Navigate(long long delta) {
	// SHFileOperationW разворачивает модальный насос: хуки и таймер во время удаления
	// не должны сдвигать _index под внешним erase (см. _DeleteCurrentPhoto)
	if (_deleting) return;
	// Навигация сама запросит целевую страницу - прежнюю восстанавливать не нужно
	_CancelPendingAuto(false);
	const long long count = (long long)_playlist.size();
	_userNavigated = true;
	_stepDirection = delta < 0 ? -1 : 1;
	long long index = ((long long)_index + delta) % count;
	if (index < 0) index += count;
	_index = (size_t)index;
	_ShowCurrent();
	// любое ручное перелистывание откладывает автопереход на полный интервал
	_ResetAutoTimer();
}

void GalleryService::_OnKeyAction(GalleryKeyAction action) {
	if (!_running || _playlist.empty()) return;

	switch (action) {
	case GalleryKeyAction::PagePrev:
		_Navigate(-1);
		break;
	case GalleryKeyAction::PageNext:
		_Navigate(+1);
		break;
	case GalleryKeyAction::First:
		if (_index != 0) {
			_CancelPendingAuto(false);
			_userNavigated = true;
			_index = 0;
			_ShowCurrent();
			_ResetAutoTimer();
		}
		break;
	case GalleryKeyAction::Last:
		if (_index != _playlist.size() - 1) {
			_CancelPendingAuto(false);
			_userNavigated = true;
			_index = _playlist.size() - 1;
			_ShowCurrent();
			_ResetAutoTimer();
		}
		break;
	case GalleryKeyAction::TogglePause:
		_SetPaused(!_paused);
		break;
	case GalleryKeyAction::OpenMenu:
	{
		// Num6: меню по центру кадра (у правой кнопки точка - курсор). Из хука нельзя блокироваться - через диспетчер
		const RECT frame = PhotoFrameRect();
		const POINT center{ (frame.left + frame.right) / 2, (frame.top + frame.bottom) / 3 };
		App::Get().Dispatcher().TryEnqueue([center] { GalleryService::Get()._ShowContextMenu(center, false); });
		break;
	}
	case GalleryKeyAction::DeletePhoto:
		_DeleteCurrentPhoto();
		break;
	case GalleryKeyAction::FavoritePhoto:
		_DeleteCurrentPhoto(true);
		break;
	case GalleryKeyAction::Stop:
		Stop();
		break;
	case GalleryKeyAction::PassThrough:
		break;
	}
}

// Одна страница на полный щелчок колеса. «Плавные» колёса (манипуляторы Win11,
// тачпад) присылают много мелких событий: доли копятся, а листаем целыми щелчками —
// иначе прокрутка уходит через край. Возвращает число страниц со знаком
// (минус — к предыдущему). Чистая функция: есть что проверить тестом без показа.
static int WheelPageSteps(int& accumulator, short wheelDelta) noexcept {
	accumulator += wheelDelta;

	int steps = 0;
	while (accumulator >= WHEEL_DELTA) {
		accumulator -= WHEEL_DELTA;
		++steps;
	}
	while (accumulator <= -WHEEL_DELTA) {
		accumulator += WHEEL_DELTA;
		--steps;
	}
	return steps;
}

void GalleryService::_OnMouseWheel(short wheelDelta) {
	if (!_running || _playlist.empty()) return;
	const int steps = WheelPageSteps(_wheelAccum, wheelDelta);
	// колесо вниз — следующее фото, вверх — предыдущее; колесо НЕ стрелки:
	// список апскейлеров на него не реагирует и не закрывается
	if (steps != 0) {
		_Navigate(-steps);
	}
}

}
