#include "pch.h"
#include "SettingsPage.h"
#if __has_include("SettingsPage.g.cpp")
#include "SettingsPage.g.cpp"
#endif
#include "ControlHelper.h"

using namespace ::GMagpie;
using namespace winrt;
using namespace Windows::UI::Xaml::Input;

namespace winrt::GMagpie::implementation {

void SettingsPage::InitializeComponent() {
	SettingsPageT::InitializeComponent();

	ResourceLoader resourceLoader =
		ResourceLoader::GetForCurrentView(L"Microsoft.UI.Xaml/Resources");
	hstring versionStr = resourceLoader.GetString(L"SettingsButtonName");
	SettingsPageFrame().Title(versionStr);
}

void SettingsPage::ComboBox_DropDownOpened(IInspectable const& sender, IInspectable const&) const {
	ControlHelper::ComboBox_DropDownOpened(sender);
}

void SettingsPage::ApiPortNumberBox_KeyDown(IInspectable const& sender, KeyRoutedEventArgs const& args) const {
	if (args.Key() == Windows::System::VirtualKey::Enter) {
		ViewModel().GalleryApiPort(sender.as<Microsoft::UI::Xaml::Controls::NumberBox>().Value());
	}
}

void SettingsPage::ApiPortNumberBox_LostFocus(IInspectable const& sender, RoutedEventArgs const&) const {
	ViewModel().GalleryApiPort(sender.as<Microsoft::UI::Xaml::Controls::NumberBox>().Value());
}

}
