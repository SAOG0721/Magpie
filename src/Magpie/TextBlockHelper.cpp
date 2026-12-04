#include "pch.h"
#include "TextBlockHelper.h"
#if __has_include("TextBlockHelper.g.cpp")
#include "TextBlockHelper.g.cpp"
#endif
#include "Win32Helper.h"
#include "App.h"

using namespace ::Magpie;
using namespace winrt;
using namespace Windows::UI::Xaml::Controls;

namespace winrt::Magpie::implementation {

DependencyProperty TextBlockHelper::_isAutoTooltipEnabledProperty{ nullptr };

void TextBlockHelper::RegisterDependencyProperties() {
    _isAutoTooltipEnabledProperty = DependencyProperty::RegisterAttached(
        L"IsAutoTooltipEnabled",
        xaml_typename<bool>(),
        { hstring(L"Magpie.TextBlockHelper"), Interop::TypeKind::Metadata },
        PropertyMetadata(box_value(false), _OnIsAutoTooltipEnabledChanged)
    );
}

void TextBlockHelper::_OnIsAutoTooltipEnabledChanged(DependencyObject const& sender, DependencyPropertyChangedEventArgs const& args) {
    TextBlock tb = sender.try_as<TextBlock>();

    bool newValue = args.NewValue().try_as<bool>().value();
    _SetTooltipBasedOnTrimmingState(tb, newValue);

    if (newValue) {
        tb.SizeChanged([](IInspectable const& sender, SizeChangedEventArgs const&) {
            if (TextBlock current = sender.try_as<TextBlock>(); current && current.IsLoaded()) {
                _SetTooltipBasedOnTrimmingState(current, true);
            }
        });
        tb.Unloaded([](IInspectable const& sender, RoutedEventArgs const&) {
            if (TextBlock current = sender.try_as<TextBlock>()) {
                if (ToolTipService::GetToolTip(current) != nullptr) {
                    ToolTipService::SetToolTip(current, nullptr);
                }
            }
        });
        tb.RegisterPropertyChangedCallback(
            TextBlock::TextProperty(),
            [](DependencyObject const& sender, DependencyProperty const&) {
                winrt::weak_ref<TextBlock> weakTb = winrt::make_weak(sender.try_as<TextBlock>());
                // 等待布局更新
                App::Get().Dispatcher().TryEnqueue(
                    DispatcherQueuePriority::Low,
                    [weakTb = std::move(weakTb)]() {
                        if (TextBlock current = weakTb.get(); current && current.IsLoaded()) {
                            _SetTooltipBasedOnTrimmingState(current, true);
                        }
                    }
                );
            }
        );
    } else {
        // 不支持取消
        assert(false);
    }
}

void TextBlockHelper::_SetTooltipBasedOnTrimmingState(const TextBlock& tb, bool isAttached) {
    if (!tb) {
        return;
    }

    const winrt::IInspectable existing = ToolTipService::GetToolTip(tb);
    // 检查是否存在 tooltip
    if (isAttached && tb.IsTextTrimmed()) {
        const hstring text = tb.Text();
        if (Win32Helper::GetOSVersion().IsWin10()) {
            if (ToolTip existingTip = existing.try_as<ToolTip>()) {
                if (const auto existingText = existingTip.Content().try_as<hstring>();
                    existingText && *existingText == text && existingTip.RequestedTheme() == tb.ActualTheme()) {
                    return;
                }
            }
            // 显式设置 Tooltip 的主题
            ToolTip tooltip;
            tooltip.Content(box_value(text));
            tooltip.RequestedTheme(tb.ActualTheme());
            ToolTipService::SetToolTip(tb, tooltip);
        } else {
            if (const auto existingText = existing.try_as<hstring>();
                existingText && *existingText == text) {
                return;
            }
            ToolTipService::SetToolTip(tb, box_value(text));
        }
    } else if (existing != nullptr) {
        ToolTipService::SetToolTip(tb, nullptr);
    }
}

}
