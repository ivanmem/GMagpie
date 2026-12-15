#pragma once

struct CommonSharedConstants {
	// GMagpie-имена специально отличаются от upstream-Magpie: обе программы
	// должны запускаться одновременно, а мьютекс/сообщения — общий ресурс системы
	static constexpr const wchar_t* SINGLE_INSTANCE_MUTEX_NAME = L"{d25d7cdb-b813-432d-87a4-26acfc07c899}";
	static constexpr const wchar_t* TOUCH_HELPER_SINGLE_INSTANCE_MUTEX_NAME = L"{042e39d1-9f11-4304-8634-112ae210862e}";

	static constexpr const wchar_t* MAIN_WINDOW_CLASS_NAME = L"Magpie_Main";
	static constexpr const wchar_t* TITLE_BAR_WINDOW_CLASS_NAME = L"Magpie_TitleBar";
	static constexpr const wchar_t* NOTIFY_ICON_WINDOW_CLASS_NAME = L"Magpie_NotifyIcon";
	static constexpr const wchar_t* HOTKEY_WINDOW_CLASS_NAME = L"Magpie_Hotkey";
	static constexpr const wchar_t* SCALING_WINDOW_CLASS_NAME = L"Window_GMagpie_967EB565-6F73-4E94-AE53-00CC42592A22";
	static constexpr const wchar_t* RENDERER_CHILD_WINDOW_CLASS_NAME = L"Magpie_Renderer";
	static constexpr const wchar_t* SCALING_BORDER_HELPER_WINDOW_CLASS_NAME = L"Magpie_ScalingBorderHelper";
	static constexpr const wchar_t* DDF_WINDOW_CLASS_NAME = L"Window_Magpie_C322D752-C866-4630-91F5-32CB242A8930";
	static constexpr const wchar_t* TOUCH_HELPER_WINDOW_CLASS_NAME = L"GMagpie_TouchHelper";
	static constexpr const wchar_t* TOUCH_HELPER_HOLE_WINDOW_CLASS_NAME = L"Magpie_TouchHelperHole";
	static constexpr const wchar_t* TOAST_WINDOW_CLASS_NAME = L"Magpie_Toast";
	// Строка состояния фотогалереи; рендер сообщает ей, применён ли апскейл к показанной странице
	static constexpr const wchar_t* GALLERY_STATUS_WINDOW_CLASS_NAME = L"GMagpie.GalleryStatus";

	static constexpr const wchar_t* LOGS_DIR = L"logs";
	static constexpr const wchar_t* LOG_PATH = L"logs\\magpie.log";
	static constexpr const wchar_t* REGISTER_TOUCH_HELPER_LOG_PATH = L"logs\\register_touch_helper.log";
	static constexpr const wchar_t* TOUCH_HELPER_LOG_NAME = L"magpie_touch_helper.log";
	static constexpr const wchar_t* UPDATER_LOG_NAME = L"magpie_updater.log";

	static constexpr const wchar_t* CONFIG_DIR = L"config";
	static constexpr const wchar_t* CONFIG_FILENAME = L"config.json";
	static constexpr const wchar_t* SOURCES_DIR = L"sources";
	static constexpr const wchar_t* EFFECTS_DIR = L"effects";
	static constexpr const wchar_t* CACHE_DIR = L"cache";
	static constexpr const wchar_t* UPDATE_DIR = L"update";

	static constexpr const wchar_t* OPTION_LAUNCH_WITHOUT_WINDOW = L"-t";

	static constexpr UINT WM_NOTIFY_ICON = WM_USER;
	static constexpr UINT WM_FRONTEND_RENDER = WM_USER + 1;
	static constexpr UINT WM_FRONTEND_RENDER_DLSSFG = WM_USER + 2;
	static constexpr UINT WM_OVERLAY_KEY_INPUT = WM_USER + 3;
	static constexpr UINT WM_OVERLAY_CHAR_INPUT = WM_USER + 4;
	static constexpr UINT WM_OVERLAY_VIRTUAL_MOUSE = WM_USER + 5;
	// wParam - PhotoUpscaleState
	static constexpr UINT WM_GALLERY_UPSCALE_STATE = WM_APP + 0x47;
	enum PhotoUpscaleState : WPARAM { PHOTO_UPSCALE_PENDING = 0, PHOTO_UPSCALE_APPLIED = 1, PHOTO_UPSCALE_NOT_NEEDED = 2 };

	// Имена констант сохранены, значения — GMagpie: иначе SHOWME/QUIT одного
	// экземпляра доставались бы соседней программе Magpie
	static constexpr const wchar_t* WM_MAGPIE_SHOWME = L"WM_GMAGPIE_SHOWME";
	static constexpr const wchar_t* WM_MAGPIE_QUIT = L"WM_GMAGPIE_QUIT";
	static constexpr const wchar_t* WM_MAGPIE_SCALINGCHANGED = L"GMagpieScalingChanged";
	static constexpr const wchar_t* WM_MAGPIE_TOUCHHELPER = L"GMagpieTouchHelper";

	static constexpr const wchar_t* APP_RESOURCE_MAP_ID = L"GMagpie/Resources";

	static constexpr const int LOG_MAX_SIZE = 500000;
};
