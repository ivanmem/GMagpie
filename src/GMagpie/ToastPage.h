#pragma once
#include "ToastPage.g.h"
#include "Event.h"

namespace winrt::GMagpie::implementation {

struct ToastPage : ToastPageT<ToastPage>, wil::notify_property_changed_base<ToastPage> {
	ToastPage(uint64_t hwndToast);

	void InitializeComponent();

	Imaging::SoftwareBitmapSource Logo() const noexcept {
		return _logo;
	}

	bool IsLogoShown() const noexcept {
		return _isLogoShown;
	}

	fire_and_forget ShowMessageOnWindow(
		std::wstring title,
		std::wstring message,
		HWND hwndTarget,
		bool showLogo,
		std::chrono::milliseconds displayDuration,
		bool bottomRightAnchor = false);

	void Close() {
		_oldTeachingTip = nullptr;
		_isClosed = true;
	}

private:
	void _UpdateTheme();

	void _IsLogoShown(bool value);

	// размер пузыря тоста в physical px: сам TeachingTip в dialog-режиме не имеет
	// размера (0), пузырь лежит в child-элементе его popup'а
	SIZE _MeasureTip() noexcept;

	::GMagpie::MultithreadEvent<bool>::EventRevoker _appThemeChangedRevoker;

	Imaging::SoftwareBitmapSource _logo{ nullptr };
	HWND _hwndToast;
	MUXC::TeachingTip _oldTeachingTip{ nullptr };
	bool _isLogoShown = true;
	// якорь тоста в правом нижнем углу кадра (галерея: тост не должен перекрывать
	// центр фотографии); _tipSize - измеренный размер пузыря TeachingTip в px,
	// чтобы он целиком помещался с отступом от правого края
	bool _bottomRightAnchor = false;
	SIZE _tipSize{};
	// 防止退出时崩溃
	bool _isClosed = false;
};

}
