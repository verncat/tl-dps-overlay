#pragma once

#include "protocol.h"
#include "resource.h"

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include <array>

namespace dps
{
// Reuses the overlay's embedded PNGs. GDI+ streams live until their bitmaps die.
class HistoryWeaponIcons
{
public:
	HistoryWeaponIcons() = default;
	HistoryWeaponIcons(const HistoryWeaponIcons &) = delete;
	HistoryWeaponIcons &operator=(const HistoryWeaponIcons &) = delete;

	~HistoryWeaponIcons()
	{
		for (auto &icon : icons)
		{
			delete icon.bitmap;
			if (icon.stream) icon.stream->Release();
		}
		if (token) Gdiplus::GdiplusShutdown(token);
	}

	bool draw(HDC dc, std::uint8_t id, const RECT &bounds) const
	{
		if (id == 0 || id >= icons.size()) return false;
		auto &icon = icons[id];
		if (!icon.loaded)
		{
			icon.loaded = true;
			load(id, icon);
		}
		if (!icon.bitmap) return false;
		Gdiplus::Graphics graphics(dc);
		graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
		return graphics.DrawImage(icon.bitmap, Gdiplus::Rect(bounds.left, bounds.top,
			bounds.right - bounds.left, bounds.bottom - bounds.top)) == Gdiplus::Ok;
	}

private:
	struct Icon
	{
		IStream *stream = nullptr;
		Gdiplus::Bitmap *bitmap = nullptr;
		bool loaded = false;
	};

	void load(std::uint8_t id, Icon &icon) const
	{
		constexpr std::array<int, MAX_WEAPON_ID + 1> resources{
			0, IDR_WEAPON_DAGGER, IDR_WEAPON_SWORD, IDR_WEAPON_SWORD2H, IDR_WEAPON_STAFF,
			IDR_WEAPON_BOW, IDR_WEAPON_CROSSBOW, IDR_WEAPON_WAND, IDR_WEAPON_SPEAR, IDR_WEAPON_ORB};
		if (!token)
		{
			Gdiplus::GdiplusStartupInput input;
			ULONG_PTR startup_token = 0;
			if (Gdiplus::GdiplusStartup(&startup_token, &input, nullptr) != Gdiplus::Ok) return;
			token = startup_token;
		}
		const HMODULE module = GetModuleHandleW(nullptr);
		const HRSRC res = FindResourceW(module, MAKEINTRESOURCEW(resources[id]), MAKEINTRESOURCEW(10)); // RT_RCDATA
		if (!res) return;
		const DWORD size = SizeofResource(module, res);
		const void *bytes = LockResource(LoadResource(module, res));
		if (!size || !bytes || FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &icon.stream))) return;
		ULONG written = 0;
		LARGE_INTEGER start{};
		if (FAILED(icon.stream->Write(bytes, size, &written)) || written != size ||
			FAILED(icon.stream->Seek(start, STREAM_SEEK_SET, nullptr))) return;
		auto *bitmap = Gdiplus::Bitmap::FromStream(icon.stream);
		if (bitmap && bitmap->GetLastStatus() == Gdiplus::Ok) icon.bitmap = bitmap;
		else delete bitmap;
	}

	mutable ULONG_PTR token = 0;
	mutable std::array<Icon, MAX_WEAPON_ID + 1> icons{};
};
}
