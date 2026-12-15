#pragma once
#include "HomeViewModel.g.h"
#include "Event.h"
#include "GalleryService.h"

namespace winrt::GMagpie::implementation {

struct HomeViewModel : HomeViewModelT<HomeViewModel>, wil::notify_property_changed_base<HomeViewModel> {
	HomeViewModel();
	bool ShowDlssNrStatus() const;
	hstring DlssNrStatusSummary() const;
	void OpenDlssNrEffects();
	bool ShowRecentIssue() const noexcept;
	void ShowRecentIssue(bool value);
	hstring RecentIssueSummary() const noexcept;
	MUXC::InfoBarSeverity RecentIssueSeverity() const noexcept;
	bool HasRecentIssueAction() const noexcept;
	hstring RecentIssueActionText() const;
	bool ShowIssueHistory() const noexcept;
	void InvokeRecentIssueAction();
	fire_and_forget ShowRecentIssueDetails() noexcept;

	hstring TimerDescription() const noexcept;
	bool IsTimerOn() const noexcept;
	double TimerProgressRingValue() const noexcept;
	hstring TimerLabelText() const noexcept;
	bool IsNotRunning() const noexcept;

	hstring TimerButtonText(bool windowedMode) const noexcept;
	hstring TimerButtonTooltip(bool windowedMode) const noexcept;
	void ToggleTimerFullscreen() const noexcept;
	void ToggleTimerWindowed() const noexcept;

	uint32_t Delay() const noexcept;
	void Delay(uint32_t value);
	hstring DelayText() const noexcept;

	bool ShowUpdateCard() const noexcept {
		return _showUpdateCard;
	}
	void ShowUpdateCard(bool value) noexcept;
	hstring UpdateCardTitle() const noexcept;
	bool IsAutoCheckForUpdates() const noexcept;
	void IsAutoCheckForUpdates(bool value) noexcept;
	void ReleaseNotes();
	void RemindMeLater();

	// Фотогалерея: выбор папки и запуск GalleryService, интервал автолистания
	double GalleryInterval() const noexcept;
	void GalleryInterval(double value) noexcept;
	// Пункт «Открыть в галерее» в контекстном меню Проводника (реестр HKCU)
	bool GalleryShellMenu() const noexcept;
	void GalleryShellMenu(bool value);
	fire_and_forget PickGalleryFolder() noexcept;
	void ResumeGallery();
	void StopGallery() noexcept;
	// Есть ли что продолжать: папка прошлой сессии всё ещё доступна
	bool HasGalleryResume() const noexcept;
	hstring GalleryResumeInfo() const noexcept;
	// Прогресс идущего показа рядом с «Продолжить»: "N / M", как в строке состояния
	// показа; пусто, когда показа нет
	hstring GalleryProgressText() const noexcept;
	// Состояния карточки альбома: показ идёт / есть что продолжить / альбома ещё нет
	bool IsGalleryRunning() const noexcept;
	bool ShowGalleryContinue() const noexcept { return !IsGalleryRunning() && HasGalleryResume(); }
	bool ShowGalleryEmpty() const noexcept { return !IsGalleryRunning() && !HasGalleryResume(); }
	// Имя папки альбома - заголовок карточки (полный путь - в описании)
	hstring GalleryAlbumName() const noexcept;
	// Папка «В избранное»: свой путь или описание варианта по умолчанию (..\favorite рядом с альбомом)
	hstring GalleryFavoriteFolder() const noexcept;
	bool HasCustomFavoriteFolder() const noexcept;
	fire_and_forget PickGalleryFavoriteFolder() noexcept;
	void ResetGalleryFavoriteFolder() noexcept;

private:
	void _ScalingService_IsTimerOnChanged(bool value, bool windowedMode);

	void _RaiseGalleryResumeChanged();
	void _NotifyGalleryStartFailure();

	::GMagpie::Event<size_t, size_t>::EventRevoker _galleryProgressRevoker;
	// Поздний провал старта: Start вернул true, но показ так и не начался
	::GMagpie::Event<::GMagpie::GalleryStartFailure>::EventRevoker _galleryStartFailureRevoker;
	// Интервал изменён из окна галереи: поле главной страницы обновляется сразу
	::GMagpie::Event<double>::EventRevoker _galleryIntervalRevoker;

	void _ScalingService_TimerTick(double);
	void _ScalingService_IsScalingChanged(bool);
	void _ToggleTimer(bool windowedMode) const noexcept;

	::GMagpie::Event<bool, bool>::EventRevoker _isTimerOnRevoker;
	::GMagpie::Event<>::EventRevoker _issueChangedRevoker;
	::GMagpie::Event<double>::EventRevoker _timerTickRevoker;
	::GMagpie::Event<bool>::EventRevoker _isScalingChangedRevoker;
	::GMagpie::Event<bool>::EventRevoker _isShowOnHomePageChangedRevoker;

	bool _showUpdateCard = false;

	std::wstring _galleryFolder;
	// Интервал автолистания своей копии не имеет: единственный источник - AppSettings,
	// окно галереи сообщает о смене через GalleryService::IntervalChanged
};

}
