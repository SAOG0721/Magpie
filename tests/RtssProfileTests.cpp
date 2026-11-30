#include "../src/Magpie/RtssProfileAccess.h"
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace Magpie;

namespace {
unsigned checks = 0;
void Require(bool condition, const char* message) {
	++checks;
	if (!condition) throw std::runtime_error(message);
}
}

int main() {
	try {
		// MSI publisher is accepted for both RTSS (allowStandaloneRtss=true) and MSIAfterburner (allowStandaloneRtss=false), case-insensitively.
		for (const bool allowStandalone : { false, true }) {
			Require(RtssProfileAccess::IsTrustedPublisher(
				L"MICRO-STAR INTERNATIONAL CO., LTD.", L"MICRO-STAR INTERNATIONAL CO., LTD.", L"TW", allowStandalone),
				"MSI exact casing accepted");
			Require(RtssProfileAccess::IsTrustedPublisher(
				L"", L"micro-star international co., ltd.", L"", allowStandalone),
				"MSI lowercase organization accepted");
			Require(RtssProfileAccess::IsTrustedPublisher(
				L"Micro-Star International Co., Ltd.", L"Micro-Star International Co., Ltd.", L"tw", allowStandalone),
				"MSI mixed case accepted");
		}

		// Standalone Unwinder publisher is accepted ONLY when allowStandaloneRtss == true (RTSS), and rejected when false (MSIAfterburner).
		Require(RtssProfileAccess::IsTrustedPublisher(
			L"Alexey Nicolaychuk", L"Alexey Nicolaychuk", L"RU", true),
			"Unwinder exact casing accepted for standalone RTSS");
		Require(RtssProfileAccess::IsTrustedPublisher(
			L"alexey nicolaychuk", L"ALEXEY NICOLAYCHUK", L"ru", true),
			"Unwinder case-insensitive accepted for standalone RTSS");
		Require(RtssProfileAccess::IsTrustedPublisher(
			L"aLeXeY nIcOlAyChUk", L"AlExEy NiCoLaYcHuK", L"Ru", true),
			"Unwinder mixed case accepted for standalone RTSS");

		Require(!RtssProfileAccess::IsTrustedPublisher(
			L"Alexey Nicolaychuk", L"Alexey Nicolaychuk", L"RU", false),
			"Unwinder rejected when allowStandaloneRtss is false (MSIAfterburner MSI-only rule)");
		Require(!RtssProfileAccess::IsTrustedPublisher(
			L"alexey nicolaychuk", L"alexey nicolaychuk", L"ru", false),
			"Unwinder lowercase rejected when allowStandaloneRtss is false");

		// Spoofed, partial, and empty publisher fields are rejected in both modes.
		for (const bool allowStandalone : { false, true }) {
			Require(!RtssProfileAccess::IsTrustedPublisher(L"", L"", L"", allowStandalone), "Empty fields rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"Alexey Nicolaychuk", L"Alexey Nicolaychuk", L"US", allowStandalone), "Wrong country rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"Alexey Nicolaychuk", L"Alexey Nicolaychuk", L"", allowStandalone), "Missing country rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"Alexey Nicolaychuk", L"Alexey Nicolaychuk", L"RU ", allowStandalone), "Trailing space in country rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"Alexey Nicolaychuk", L"Unwinder", L"RU", allowStandalone), "Wrong organization rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"Alexey Nicolaychuk", L"", L"RU", allowStandalone), "Missing organization rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"Other Author", L"Alexey Nicolaychuk", L"RU", allowStandalone), "Wrong CN rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"", L"Alexey Nicolaychuk", L"RU", allowStandalone), "Missing CN rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"MICRO-STAR INTERNATIONAL CO., LTD.", L"MICRO-STAR INTERNATIONAL", L"TW", allowStandalone), "Truncated MSI organization rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"MICRO-STAR INTERNATIONAL CO., LTD.", L"MICRO-STAR INTERNATIONAL CO., LTD. Evil", L"TW", allowStandalone), "Suffixed MSI organization rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"MICRO-STAR INTERNATIONAL CO., LTD.", L"", L"TW", allowStandalone), "MSI in CN only with empty O rejected");
			Require(!RtssProfileAccess::IsTrustedPublisher(L"Contoso", L"Contoso Ltd.", L"US", allowStandalone), "Random publisher rejected");
		}

		std::cout << "RTSS profile trust: " << checks << " checks passed\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
