#pragma once
#include "HomePage.g.h"
#include "HomeViewModel.h"
#include "Event.h"

namespace winrt::GMagpie::implementation {

struct HomePage : HomePageT<HomePage> {
	void InitializeComponent();

	fire_and_forget CaptureSourceButton_Click(IInspectable const&, RoutedEventArgs const&);

	void RegionPickButton_Click(IInspectable const&, RoutedEventArgs const&);

	void TimerSlider_Loaded(IInspectable const& sender, RoutedEventArgs const&) const;

	void NumberBox_Loaded(IInspectable const& sender, RoutedEventArgs const&) const;

	winrt::GMagpie::HomeViewModel ViewModel() const noexcept {
		return *_viewModel;
	}

	void InfoBar_SizeChanged(IInspectable const& sender, SizeChangedEventArgs const&) const;

private:
	void _UpdateCaptureSourceCard();

	com_ptr<HomeViewModel> _viewModel = make_self<HomeViewModel>();
	::GMagpie::Event<bool>::EventRevoker _captureSourceStateChanged;
	::GMagpie::Event<bool>::EventRevoker _regionPickerStateChanged;
};

}

BASIC_FACTORY(HomePage)
