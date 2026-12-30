// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License 2.0 for more details.

// A copy of the GPL 2.0 should have been included with the program.
// If not, see http://www.gnu.org/licenses/

// Official git repository and contact information can be found at
// https://github.com/hrydgard/ppsspp and http://www.ppsspp.org/.

#include <algorithm>
#include <string>

#include "Common/Common.h"
#include "Common/Data/Text/I18n.h"
#include "Common/Serialize/Serializer.h"
#include "Common/Serialize/SerializeFuncs.h"
#include "Common/StringUtils.h"
#include "Core/Config.h"
#include "Core/Dialog/PSPStoreDialog.h"
#include "Core/HLE/ErrorCodes.h"
#include "Core/HLE/sceCtrl.h"
#include "Core/HLE/sceKernelMemory.h"
#include "Core/Util/PPGeDraw.h"

static const int STORE_INIT_DELAY_US = 200000;
static const int STORE_SHUTDOWN_DELAY_US = 40000;

struct LocalStoreItem {
	const char *titleKey;
	const char *title;
	const char *descKey;
	const char *desc;
};

static const LocalStoreItem kLocalStoreItems[] = {
	{ "LocalStoreDemoPack", "PSP Demo Pack", "LocalStoreDemoPackDesc", "A collection of playable PSP demos, ready to try." },
	{ "LocalStoreThemePack", "PSP Theme Pack", "LocalStoreThemePackDesc", "Wallpapers and XMB theme previews for your PSP." },
	{ "LocalStoreMusicPack", "PSP Music Pack", "LocalStoreMusicPackDesc", "A selection of local music tracks for your PSP." },
	{ "LocalStoreVideoPack", "PSP Video Pack", "LocalStoreVideoPackDesc", "Short videos and trailers prepared for local viewing." },
	{ "LocalStoreHomebrewPack", "PSP Homebrew Collection", "LocalStoreHomebrewPackDesc", "A package of homebrew apps and games for your Memory Stick." },
};

static const int kLocalStoreItemCount = (int)ARRAY_SIZE(kLocalStoreItems);

static std::string AsciiLower(std::string_view s) {
	std::string out;
	out.reserve(s.size());
	for (char c : s) {
		out.push_back((c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c);
	}
	return out;
}

bool IsPlayStationStoreUrl(std::string_view url) {
	const std::string lower = AsciiLower(url);
	if (startsWith(lower, "pspstore:")) {
		return true;
	}
	const size_t scheme = lower.find("://");
	const size_t start = scheme == std::string::npos ? 0 : scheme + 3;
	const size_t hostEnd = lower.find_first_of("/?#:", start);
	const std::string host = lower.substr(start, hostEnd == std::string::npos ? std::string::npos : hostEnd - start);
	if (host == "store.playstation.com" || endsWith(host, ".store.playstation.com")) {
		return true;
	}
	if (host == "playstation.com" || endsWith(host, ".playstation.com")) {
		if (hostEnd == std::string::npos || lower[hostEnd] != '/') {
			return false;
		}
		size_t pos = hostEnd;
		while (pos < lower.size()) {
			if (lower[pos] == '?' || lower[pos] == '#') {
				break;
			}
			if (lower[pos] == '/') {
				pos++;
				continue;
			}
			size_t segEnd = lower.find_first_of("/?#", pos);
			if (segEnd == std::string::npos) {
				segEnd = lower.size();
			}
			if (segEnd - pos == 5 && lower.compare(pos, 5, "store") == 0) {
				return true;
			}
			pos = segEnd;
		}
	}
	return false;
}

static u32 FadeColor(u32 color, u32 fade) {
	u32 alpha = (color >> 24) * fade / 255;
	return (color & 0x00FFFFFF) | (alpha << 24);
}

static PPGeStyle StoreTextStyle(PPGeAlign align, float scale, u32 fade, u32 color = 0xFFFFFFFF) {
	PPGeStyle style;
	style.align = align;
	style.scale = scale;
	style.color = FadeColor(color, fade);
	style.hasShadow = true;
	style.shadowColor = FadeColor(0x80000000, fade);
	return style;
}

void LocalStoreView::Reset() {
	selected_ = 0;
	inDetails_ = false;
	ownedMask_ = 0;
	prevButtons_ = 0;
}

void LocalStoreView::DoState(PointerWrap &p) {
	auto s = p.Section("LocalStoreView", 1);
	if (!s) {
		return;
	}
	Do(p, selected_);
	Do(p, inDetails_);
	Do(p, ownedMask_);
	if (p.mode == p.MODE_READ) {
		selected_ = std::clamp(selected_, 0, kLocalStoreItemCount - 1);
		prevButtons_ = 0;
	}
}

LocalStoreResult LocalStoreView::Update(unsigned buttons, int confirmFlag, int cancelFlag, ImageID okImage, ImageID cancelImage, u32 fade, bool fadingOut, bool finishOnPurchase) {
	auto di = GetI18NCategory(I18NCat::DIALOG);
	LocalStoreResult result = LocalStoreResult::NONE;

	const bool pressedUp = (buttons & CTRL_UP) && !(prevButtons_ & CTRL_UP);
	const bool pressedDown = (buttons & CTRL_DOWN) && !(prevButtons_ & CTRL_DOWN);
	const bool pressedConfirm = (buttons & confirmFlag) && !(prevButtons_ & confirmFlag);
	const bool pressedCancel = (buttons & cancelFlag) && !(prevButtons_ & cancelFlag);
	prevButtons_ = buttons;

	if (!fadingOut) {
		if (inDetails_) {
			if (pressedConfirm) {
				const bool alreadyOwned = (ownedMask_ & (1u << selected_)) != 0;
				if (!alreadyOwned) {
					ownedMask_ |= (1u << selected_);
				}
				if (finishOnPurchase) {
					result = LocalStoreResult::CONFIRMED;
				}
			} else if (pressedCancel) {
				inDetails_ = false;
			}
		} else {
			if (pressedUp) {
				selected_ = (selected_ + kLocalStoreItemCount - 1) % kLocalStoreItemCount;
			} else if (pressedDown) {
				selected_ = (selected_ + 1) % kLocalStoreItemCount;
			} else if (pressedConfirm) {
				inDetails_ = true;
			} else if (pressedCancel) {
				result = LocalStoreResult::CANCELED;
			}
		}
	}

	// Header.
	PPGeDrawRect(0, 0, 480, 46, FadeColor(0xE0202020, fade));
	PPGeDrawText(di->T("PlayStation Store"), 16, 10, StoreTextStyle(PPGeAlign::BOX_LEFT, 0.65f, fade));
	const std::string signedIn = ApplySafeSubstitutions(di->T("LocalStoreSignedIn"), EffectivePsnOnlineId());
	PPGeDrawText(signedIn, 466, 16, StoreTextStyle(PPGeAlign::BOX_RIGHT, 0.45f, fade, 0xFFC8D8F0));

	const LocalStoreItem &item = kLocalStoreItems[selected_];
	const bool owned = (ownedMask_ & (1u << selected_)) != 0;

	if (inDetails_) {
		PPGeDrawText(di->T(item.titleKey, item.title), 24, 62, StoreTextStyle(PPGeAlign::BOX_LEFT, 0.72f, fade));
		PPGeDrawText(di->T("LocalStoreFree"), 456, 66, StoreTextStyle(PPGeAlign::BOX_RIGHT, 0.6f, fade, 0xFFFFE082));
		PPGeDrawRect(24, 88, 456, 90, FadeColor(0x80FFFFFF, fade));
		PPGeDrawTextWrapped(di->T(item.descKey, item.desc), 24, 102, 432, 110, StoreTextStyle(PPGeAlign::BOX_LEFT, 0.55f, fade));
		if (owned) {
			PPGeDrawText(di->T("LocalStoreOwnedAlready"), 24, 214, StoreTextStyle(PPGeAlign::BOX_LEFT, 0.5f, fade, 0xFFA5D6A7));
		}
	} else {
		for (int i = 0; i < kLocalStoreItemCount; i++) {
			const float y = 60.0f + i * 31.0f;
			const bool selected = i == selected_;
			if (selected) {
				PPGeDrawRect(10, (int)y - 3, 470, (int)y + 24, FadeColor(0x804A6FA5, fade));
			}
			PPGeDrawText(di->T(kLocalStoreItems[i].titleKey, kLocalStoreItems[i].title), 22, y, StoreTextStyle(PPGeAlign::BOX_LEFT, 0.55f, fade));
			const bool ownedItem = (ownedMask_ & (1u << i)) != 0;
			PPGeDrawText(ownedItem ? di->T("LocalStoreOwned") : di->T("LocalStoreFree"), 456, y, StoreTextStyle(PPGeAlign::BOX_RIGHT, 0.5f, fade, ownedItem ? 0xFFA5D6A7 : 0xFFFFE082));
		}
	}

	// Buttons.
	PPGeStyle textStyle = StoreTextStyle(PPGeAlign::BOX_LEFT, 0.55f, fade);
	const bool showBuy = inDetails_ && !owned;
	const char *confirmLabel = showBuy ? "LocalStoreBuy" : (inDetails_ ? "LocalStoreOwned" : "Select");
	PPGeDrawImage(okImage, 183.5f, 256, 11.5f, 11.5f, textStyle);
	PPGeDrawText(di->T(confirmLabel), 183.5f + 14.5f, 252, textStyle);
	PPGeDrawImage(cancelImage, 321.5f, 256, 11.5f, 11.5f, textStyle);
	PPGeDrawText(di->T("Back"), 321.5f + 14.5f, 252, textStyle);

	return result;
}

int PSPStoreDialog::Init(u32 paramAddr) {
	if (ReadStatus() != SCE_UTILITY_STATUS_NONE) {
		return SCE_ERROR_UTILITY_INVALID_STATUS;
	}
	if (!Memory::IsValidRange(paramAddr, sizeof(pspUtilityDialogCommon))) {
		return SCE_ERROR_UTILITY_INVALID_ADDRESS;
	}
	const u32 size = Memory::ReadUnchecked_U32(paramAddr);
	if (size < sizeof(pspUtilityDialogCommon)) {
		return SCE_ERROR_UTILITY_INVALID_PARAM_SIZE;
	}
	if (!Memory::IsValidRange(paramAddr, size)) {
		return SCE_ERROR_UTILITY_INVALID_ADDRESS;
	}
	params_ = paramAddr;
	view_.Reset();

	ChangeStatusInit(STORE_INIT_DELAY_US);
	InitCommon();
	UpdateButtons();
	StartFade(true);
	return 0;
}

int PSPStoreDialog::Update(int animSpeed) {
	if (ReadStatus() != SCE_UTILITY_STATUS_RUNNING) {
		return SCE_ERROR_UTILITY_INVALID_STATUS;
	}

	UpdateButtons();
	UpdateCommon();
	UpdateFade(animSpeed);

	StartDraw();
	const LocalStoreResult result = view_.Update(buttons, okButtonFlag, cancelButtonFlag, okButtonImg, cancelButtonImg, fadeValue, IsFadingOut(), true);
	if (result != LocalStoreResult::NONE) {
		if (params_.IsValid()) {
			params_->result = result == LocalStoreResult::CONFIRMED ? SCE_UTILITY_DIALOG_RESULT_SUCCESS : SCE_UTILITY_DIALOG_RESULT_CANCEL;
			params_.NotifyWrite("DialogResult");
		}
		StartFade(false);
	}
	EndDraw();
	return 0;
}

int PSPStoreDialog::Shutdown(bool force) {
	if (ReadStatus() != SCE_UTILITY_STATUS_FINISHED && !force) {
		return SCE_ERROR_UTILITY_INVALID_STATUS;
	}

	PSPDialog::Shutdown(force);
	if (!force) {
		ChangeStatusShutdown(STORE_SHUTDOWN_DELAY_US);
	}
	return 0;
}

void PSPStoreDialog::ResetState() {
	PSPDialog::ResetState();
	view_.Reset();
	params_ = 0;
}

void PSPStoreDialog::DoState(PointerWrap &p) {
	PSPDialog::DoState(p);

	auto s = p.Section("PSPStoreDialog", 1);
	if (!s) {
		return;
	}
	Do(p, params_);
	view_.DoState(p);
}

pspUtilityDialogCommon *PSPStoreDialog::GetCommonParam() {
	if (params_.IsValid()) {
		return params_;
	}
	return nullptr;
}
