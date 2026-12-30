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

#pragma once

#include <string_view>

#include "Core/Dialog/PSPDialog.h"
#include "Core/MemMap.h"

// True for PlayStation Store pages, which are shown as the local catalog instead of a
// "open in host browser?" prompt.
bool IsPlayStationStoreUrl(std::string_view url);

enum class LocalStoreResult {
	NONE,
	CONFIRMED,
	CANCELED,
};

// The local store catalog shared by the Store Checkout utility dialog and the HtmlViewer's
// PlayStation Store mode.
class LocalStoreView {
public:
	void Reset();
	LocalStoreResult Update(unsigned buttons, int confirmFlag, int cancelFlag, ImageID okImage, ImageID cancelImage, u32 fade, bool fadingOut, bool finishOnPurchase);
	void DoState(PointerWrap &p);

private:
	int selected_ = 0;
	bool inDetails_ = false;
	u32 ownedMask_ = 0;
	unsigned prevButtons_ = 0;
};

// Stands in for the Store Checkout utility used by the PS Store client.
class PSPStoreDialog : public PSPDialog {
public:
	PSPStoreDialog(UtilityDialogType type) : PSPDialog(type) {}

	int Init(u32 paramAddr);
	int Update(int animSpeed) override;
	int Shutdown(bool force = false) override;
	void DoState(PointerWrap &p) override;
	void ResetState() override;
	pspUtilityDialogCommon *GetCommonParam() override;

protected:
	bool UseAutoStatus() override {
		return false;
	}

private:
	PSPPointer<pspUtilityDialogCommon> params_;
	LocalStoreView view_;
};
