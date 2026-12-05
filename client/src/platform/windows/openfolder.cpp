#include "platform/openfolder.hpp"

#include <filesystem>

#include <windows.h>
#include <shellapi.h>

namespace plat {

bool openFolder(const std::string& path, std::string& err)
{
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::u8path(path), ec);
	const std::wstring w = std::filesystem::u8path(path).make_preferred().wstring();
	const HINSTANCE r = ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	if (reinterpret_cast<INT_PTR>(r) <= 32) { err = "Explorer did not open; open " + path + " by hand"; return false; }
	return true;
}

}
