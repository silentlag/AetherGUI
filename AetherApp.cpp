#include "AetherApp.h"
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#include "Version.h"
#include <shlobj.h>

#include <SetupAPI.h>
#include <hidsdi.h>
#include <winhttp.h>
#include <shobjidl.h>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <winreg.h>
#include <tlhelp32.h>
#include "../AetherService/lua/AetherLua.h"
#include <fstream>
#include <sstream>
#include <map>
#include <set>
static bool IsWindowsAutoStartEnabled();
static void SetWindowsAutoStart(bool enable);
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "winhttp.lib")

static bool FileExists(const std::string& path) {
	DWORD attrs = GetFileAttributesA(path.c_str());
	return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

static std::string WideToUtf8(const std::wstring& text) {
	if (text.empty())
		return std::string();

	int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
	if (size <= 1)
		return std::string();

	std::string result(size, '\0');
	WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, &result[0], size, nullptr, nullptr);
	if (!result.empty() && result.back() == '\0')
		result.pop_back();
	return result;
}

static std::wstring Ellipsize(const std::wstring& text, size_t maxChars) {
	if (text.length() <= maxChars)
		return text;
	if (maxChars <= 3)
		return text.substr(0, maxChars);
	return text.substr(0, maxChars - 3) + L"...";
}

static std::wstring Utf8ToWide(const std::string& text) {
	if (text.empty())
		return std::wstring();

	int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0);
	if (size <= 0)
		return std::wstring();

	std::wstring result(size, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, text.c_str(), (int)text.size(), &result[0], size);
	return result;
}

static std::wstring LowerWide(std::wstring text) {
	if (!text.empty())
		CharLowerBuffW(&text[0], (DWORD)text.size());
	return text;
}

static bool WideContainsNoCase(const std::wstring& text, const wchar_t* needle) {
	if (needle == nullptr || needle[0] == 0)
		return false;
	return LowerWide(text).find(LowerWide(std::wstring(needle))) != std::wstring::npos;
}

static bool IsDefaultPluginRepoOwner(const std::wstring& owner) {
	return owner.empty() || LowerWide(owner) == LowerWide(std::wstring(AETHERGUI_GITHUB_OWNER));
}

static std::wstring GetSourceCatalogOwner(const std::wstring& configuredOwner) {
	return configuredOwner.empty() ? std::wstring(AETHERGUI_GITHUB_OWNER) : configuredOwner;
}

static std::wstring GetSourceCatalogName(const std::wstring&, const std::wstring& configuredName) {
	return configuredName.empty() ? std::wstring(AETHERGUI_GITHUB_REPO) : configuredName;
}

static std::wstring GetSourceCatalogRef(const std::wstring&, const std::wstring&, const std::wstring& configuredRef) {
	return configuredRef.empty() ? L"main" : configuredRef;
}

static bool StringEndsWithNoCase(const std::string& text, const char* suffix) {
	size_t suffixLen = strlen(suffix);
	if (text.size() < suffixLen)
		return false;
	std::string tail = text.substr(text.size() - suffixLen);
	std::transform(tail.begin(), tail.end(), tail.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
	std::string lowSuffix = suffix;
	std::transform(lowSuffix.begin(), lowSuffix.end(), lowSuffix.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
	return tail == lowSuffix;
}

static std::wstring JoinPathForDisplay(const std::wstring& left, const std::wstring& right) {
	return left.empty() ? right : (left + L"\\" + right);
}

static bool FileExistsWide(const std::wstring& path) {
	DWORD attrs = GetFileAttributesW(path.c_str());
	return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

static bool DirectoryExistsWide(const std::wstring& path) {
	DWORD attrs = GetFileAttributesW(path.c_str());
	return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

static uint64_t Fnv1aAppend(uint64_t hash, const void* data, size_t size) {
	const unsigned char* bytes = static_cast<const unsigned char*>(data);
	for (size_t i = 0; i < size; ++i) {
		hash ^= bytes[i];
		hash *= 1099511628211ull;
	}
	return hash;
}

static std::wstring HashFileWide(const std::wstring& path) {
	std::ifstream in(path, std::ios::binary);
	if (!in.good())
		return L"";

	uint64_t hash = 14695981039346656037ull;
	char buffer[8192];
	while (in.good()) {
		in.read(buffer, sizeof(buffer));
		std::streamsize read = in.gcount();
		if (read > 0)
			hash = Fnv1aAppend(hash, buffer, (size_t)read);
	}

	wchar_t text[32];
	swprintf_s(text, L"%016llX", (unsigned long long)hash);
	return text;
}

static std::wstring QuoteArg(const std::wstring& arg) {
	return L"\"" + arg + L"\"";
}

static std::wstring SanitizePathSegment(std::wstring text) {
	if (text.empty())
		return L"Plugin";
	for (wchar_t& ch : text) {
		if (ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' || ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*')
			ch = L'_';
	}
	return text;
}

static bool IsAsciiAlphaNum(wchar_t ch) {
	return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9');
}

static wchar_t LowerAscii(wchar_t ch) {
	return (ch >= L'A' && ch <= L'Z') ? (wchar_t)(ch - L'A' + L'a') : ch;
}

static std::wstring CatalogToken(const std::wstring& text) {
	std::wstring result;
	for (wchar_t ch : text) {
		if (IsAsciiAlphaNum(ch))
			result.push_back(LowerAscii(ch));
	}
	return result;
}

static std::wstring NormalizePluginIdentity(const std::wstring& text) {
	std::wstring token = CatalogToken(text);
	const std::wstring suffixes[] = { L"aether", L"native", L"plugin", L"filter", L"filters", L"port", L"otd" };
	bool changed = true;
	while (changed && !token.empty()) {
		changed = false;
		for (const std::wstring& suffix : suffixes) {
			if (token.length() > suffix.length() + 3 && token.rfind(suffix) == token.length() - suffix.length()) {
				token.resize(token.length() - suffix.length());
				changed = true;
			}
		}
	}
	return token;
}

static std::vector<std::wstring> CatalogWords(const std::wstring& text) {
	std::vector<std::wstring> words;
	std::wstring word;
	wchar_t prev = 0;
	for (wchar_t raw : text) {
		if (!IsAsciiAlphaNum(raw)) {
			if (!word.empty()) {
				words.push_back(word);
				word.clear();
			}
			prev = 0;
			continue;
		}

		bool newCamelWord = prev >= L'a' && prev <= L'z' && raw >= L'A' && raw <= L'Z';
		if (newCamelWord && !word.empty()) {
			words.push_back(word);
			word.clear();
		}
		word.push_back(LowerAscii(raw));
		prev = raw;
	}
	if (!word.empty())
		words.push_back(word);
	return words;
}

static bool IsCatalogStopWord(const std::wstring& word) {
	return word == L"otd" || word == L"aether" || word == L"plugin" ||
		word == L"plugins" || word == L"filter" || word == L"filters" ||
		word == L"native" || word == L"driver" || word == L"smoothing" ||
		word == L"interpolator" || word == L"abstract" || word == L"qbit";
}

static bool CatalogNamesMatch(const std::wstring& left, const std::wstring& right) {
	std::wstring leftToken = CatalogToken(left);
	std::wstring rightToken = CatalogToken(right);
	if (leftToken.empty() || rightToken.empty())
		return false;
	if (leftToken == rightToken || leftToken.find(rightToken) != std::wstring::npos || rightToken.find(leftToken) != std::wstring::npos)
		return true;

	std::wstring leftIdentity = NormalizePluginIdentity(left);
	std::wstring rightIdentity = NormalizePluginIdentity(right);
	if (!leftIdentity.empty() && !rightIdentity.empty() &&
		(leftIdentity == rightIdentity || leftIdentity.find(rightIdentity) != std::wstring::npos || rightIdentity.find(leftIdentity) != std::wstring::npos))
		return true;

	std::vector<std::wstring> leftWords = CatalogWords(left);
	std::vector<std::wstring> rightWords = CatalogWords(right);
	for (const std::wstring& lw : leftWords) {
		if (lw.length() < 5 || IsCatalogStopWord(lw))
			continue;
		for (const std::wstring& rw : rightWords) {
			if (rw.length() < 5 || IsCatalogStopWord(rw))
				continue;
			if (lw == rw)
				return true;
		}
	}
	return false;
}

static std::string QuoteCommandArg(const std::string& arg) {
	std::string quoted = "\"";
	for (char ch : arg) {
		if (ch == '"')
			quoted += "\\\"";
		else
			quoted += ch;
	}
	quoted += "\"";
	return quoted;
}

static bool RunHiddenProcess(std::wstring commandLine, const std::wstring& workingDir, DWORD& exitCode, DWORD timeoutMs = 10 * 60 * 1000) {
	exitCode = 1;
	std::vector<wchar_t> cmd(commandLine.begin(), commandLine.end());
	cmd.push_back(0);

	STARTUPINFOW si = {};
	PROCESS_INFORMATION pi = {};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;

	BOOL started = CreateProcessW(
		nullptr,
		cmd.data(),
		nullptr,
		nullptr,
		FALSE,
		CREATE_NO_WINDOW,
		nullptr,
		workingDir.empty() ? nullptr : workingDir.c_str(),
		&si,
		&pi);

	if (!started)
		return false;

	DWORD waitResult = WaitForSingleObject(pi.hProcess, timeoutMs);
	if (waitResult == WAIT_TIMEOUT) {
		TerminateProcess(pi.hProcess, WAIT_TIMEOUT);
		exitCode = WAIT_TIMEOUT;
	}
	else {
		GetExitCodeProcess(pi.hProcess, &exitCode);
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return true;
}

static std::wstring FindMSBuildPath() {
	const wchar_t* paths[] = {
		L"C:\\Program Files\\Microsoft Visual Studio\\18\\Community\\MSBuild\\Current\\Bin\\MSBuild.exe",
		L"C:\\Program Files\\Microsoft Visual Studio\\18\\BuildTools\\MSBuild\\Current\\Bin\\MSBuild.exe",
		L"C:\\Program Files\\Microsoft Visual Studio\\18\\Professional\\MSBuild\\Current\\Bin\\MSBuild.exe",
		L"C:\\Program Files\\Microsoft Visual Studio\\18\\Enterprise\\MSBuild\\Current\\Bin\\MSBuild.exe",
		L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\MSBuild\\Current\\Bin\\MSBuild.exe",
		L"C:\\Program Files\\Microsoft Visual Studio\\2022\\BuildTools\\MSBuild\\Current\\Bin\\MSBuild.exe",
		L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Professional\\MSBuild\\Current\\Bin\\MSBuild.exe",
		L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Enterprise\\MSBuild\\Current\\Bin\\MSBuild.exe"
	};
	for (const wchar_t* path : paths) {
		if (FileExistsWide(path))
			return path;
	}
	return L"MSBuild.exe";
}

static std::wstring FindFirstSourceFile(const std::wstring& root, const std::vector<std::wstring>& extensions) {
	namespace fs = std::filesystem;
	std::error_code ec;
	fs::path rootPath(root);
	if (!fs::exists(rootPath, ec))
		return L"";

	for (const auto& ext : extensions) {
		for (const auto& entry : fs::directory_iterator(rootPath, fs::directory_options::skip_permission_denied, ec)) {
			if (ec)
				break;
			if (entry.is_regular_file(ec) && LowerWide(entry.path().extension().wstring()) == ext)
				return entry.path().wstring();
		}
	}

	for (const auto& ext : extensions) {
		for (const auto& entry : fs::recursive_directory_iterator(rootPath, fs::directory_options::skip_permission_denied, ec)) {
			if (ec)
				break;
			if (!entry.is_regular_file(ec))
				continue;
			if (LowerWide(entry.path().extension().wstring()) == ext)
				return entry.path().wstring();
		}
	}

	return L"";
}

static std::wstring FindBuildScript(const std::wstring& root) {
	namespace fs = std::filesystem;
	std::error_code ec;
	const wchar_t* names[] = { L"build_aether_plugin.ps1", L"build_tabletdriverfilters_plugins.ps1", L"build.ps1", L"Build.ps1" };
	for (const wchar_t* name : names) {
		fs::path candidate = fs::path(root) / name;
		if (fs::exists(candidate, ec) && fs::is_regular_file(candidate, ec))
			return candidate.wstring();
	}
	for (const auto& entry : fs::recursive_directory_iterator(fs::path(root), fs::directory_options::skip_permission_denied, ec)) {
		if (ec)
			break;
		if (!entry.is_regular_file(ec))
			continue;
		std::wstring fileName = LowerWide(entry.path().filename().wstring());
		if (fileName == L"build_aether_plugin.ps1" || fileName == L"build_tabletdriverfilters_plugins.ps1")
			return entry.path().wstring();
	}
	return L"";
}

static std::wstring FindNearestBuildRoot(const std::wstring& folder) {
	namespace fs = std::filesystem;
	std::error_code ec;
	fs::path current(folder);
	if (!fs::exists(current, ec))
		return folder;
	if (fs::is_regular_file(current, ec))
		current = current.parent_path();

	while (!current.empty()) {
		if (!FindBuildScript(current.wstring()).empty() || !FindFirstSourceFile(current.wstring(), { L".sln", L".vcxproj", L".csproj" }).empty())
			return current.wstring();
		fs::path parent = current.parent_path();
		if (parent == current)
			break;
		current = parent;
	}
	return folder;
}

static bool DllHasAetherExports(const std::wstring& path) {
	HMODULE module = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
	if (!module)
		return false;
	bool hasExports = GetProcAddress(module, "AetherPluginGetInfo") != nullptr &&
		GetProcAddress(module, "AetherPluginProcess") != nullptr;
	FreeLibrary(module);
	return hasExports;
}

struct AetherGuiPluginInfo {
	int apiVersion;
	const char* name;
	const char* description;
};

struct AetherGuiPluginOptionInfo {
	int apiVersion;
	const char* key;
	const char* label;
	int type;
	double minValue;
	double maxValue;
	double defaultValue;
	const char* format;
	const char* description;
};

struct PluginOptionMetadata {
	int type = 0;
	std::string key;
	std::wstring label;
	float minValue = 0.0f;
	float maxValue = 1.0f;
	float defaultValue = 0.0f;
	std::wstring format = L"%.2f";
};

typedef int(__cdecl* AetherGuiPluginGetInfoFn)(AetherGuiPluginInfo* info);
typedef int(__cdecl* AetherGuiPluginGetOptionCountFn)();
typedef int(__cdecl* AetherGuiPluginGetOptionInfoFn)(int index, AetherGuiPluginOptionInfo* info);

static bool ReadAetherLuaMetadata(const std::wstring& path, std::wstring& name, std::wstring& description, std::vector<PluginOptionMetadata>& options) {
	std::string source;
	if (!AetherLuaReadFileBytes(path, source))
		return false;
	lua_State* L = luaL_newstate();
	if (!L)
		return false;
	AetherLuaSandbox(L);
	std::string error;
	if (!AetherLuaDoBuffer(L, source, error)) {
		lua_close(L);
		return false;
	}
	std::string metaName;
	std::string metaDescription;
	std::vector<AetherLuaOption> luaOptions;
	bool ok = AetherLuaReadMetadata(L, metaName, metaDescription, luaOptions);
	if (ok) {
		if (!metaName.empty())
			name = Utf8ToWide(metaName);
		if (!metaDescription.empty())
			description = Utf8ToWide(metaDescription);
		for (const AetherLuaOption& o : luaOptions) {
			PluginOptionMetadata m;
			m.type = o.type;
			m.key = o.key;
			m.label = o.label.empty() ? Utf8ToWide(o.key) : Utf8ToWide(o.label);
			m.minValue = (float)o.minValue;
			m.maxValue = (float)o.maxValue;
			m.defaultValue = (float)o.defaultValue;
			if (!o.format.empty())
				m.format = Utf8ToWide(o.format);
			options.push_back(m);
		}
	}
	lua_close(L);
	return ok;
}

static bool ReadAetherPluginMetadata(const std::wstring& path, std::wstring& name, std::wstring& description, std::vector<PluginOptionMetadata>& options) {
	name.clear();
	description.clear();
	options.clear();

	HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
	if (!module)
		module = LoadLibraryW(path.c_str());
	if (!module)
		return false;

	if (auto getInfo = (AetherGuiPluginGetInfoFn)GetProcAddress(module, "AetherPluginGetInfo")) {
		AetherGuiPluginInfo info = {};
		if (getInfo(&info)) {
			if (info.name && info.name[0])
				name = Utf8ToWide(info.name);
			if (info.description && info.description[0])
				description = Utf8ToWide(info.description);
		}
	}

	auto getOptionCount = (AetherGuiPluginGetOptionCountFn)GetProcAddress(module, "AetherPluginGetOptionCount");
	auto getOptionInfo = (AetherGuiPluginGetOptionInfoFn)GetProcAddress(module, "AetherPluginGetOptionInfo");
	if (getOptionCount && getOptionInfo) {
		int count = getOptionCount();
		if (count < 0)
			count = 0;
		if (count > 64)
			count = 64;

		for (int i = 0; i < count; ++i) {
			AetherGuiPluginOptionInfo info = {};
			if (!getOptionInfo(i, &info) || !info.key || !info.key[0])
				continue;

			PluginOptionMetadata option;
			option.type = info.type;
			option.key = info.key;
			option.label = Utf8ToWide(info.label && info.label[0] ? info.label : info.key);
			option.minValue = (float)info.minValue;
			option.maxValue = (float)info.maxValue;
			option.defaultValue = (float)info.defaultValue;
			if (option.maxValue < option.minValue)
				std::swap(option.minValue, option.maxValue);
			if (info.format && info.format[0])
				option.format = Utf8ToWide(info.format);
			options.push_back(option);
		}
	}

	FreeLibrary(module);
	return !name.empty() || !description.empty() || !options.empty();
}

static std::wstring FindBuiltAetherDll(const std::wstring& root) {
	namespace fs = std::filesystem;
	std::error_code ec;
	std::wstring newestFallback;
	fs::file_time_type newestTime = fs::file_time_type::min();

	for (const auto& entry : fs::recursive_directory_iterator(fs::path(root), fs::directory_options::skip_permission_denied, ec)) {
		if (ec)
			break;
		if (!entry.is_regular_file(ec))
			continue;
		if (LowerWide(entry.path().extension().wstring()) != L".dll")
			continue;

		std::wstring path = entry.path().wstring();
		if (DllHasAetherExports(path))
			return path;

		fs::file_time_type writeTime = entry.last_write_time(ec);
		if (!ec && writeTime > newestTime) {
			newestTime = writeTime;
			newestFallback = path;
		}
	}

	return newestFallback;
}

static bool BuildAetherPluginSourceFolder(const std::wstring& folder, std::wstring& dllPath, std::wstring& status) {
	if (!DirectoryExistsWide(folder)) {
		status = L"Source folder does not exist";
		return false;
	}

	std::wstring buildRoot = FindNearestBuildRoot(folder);
	std::wstring previousDllPath = FindBuiltAetherDll(buildRoot);
	std::wstring previousDllHash;
	if (!previousDllPath.empty())
		previousDllHash = HashFileWide(previousDllPath);

	std::wstring script = FindBuildScript(buildRoot);
	std::wstring commandLine;
	std::wstring buildKind;
	if (!script.empty()) {
		commandLine = L"powershell.exe -ExecutionPolicy Bypass -File " + QuoteArg(script);
		buildKind = L"PowerShell build script";
	}
	else {
		std::wstring solution = FindFirstSourceFile(buildRoot, { L".sln" });
		if (!solution.empty()) {
			commandLine = QuoteArg(FindMSBuildPath()) + L" " + QuoteArg(solution) + L" /p:Configuration=Release /p:Platform=x64";
			buildKind = L"Visual Studio solution";
		}
		else {
			std::wstring vcxproj = FindFirstSourceFile(buildRoot, { L".vcxproj" });
			if (!vcxproj.empty()) {
				commandLine = QuoteArg(FindMSBuildPath()) + L" " + QuoteArg(vcxproj) + L" /p:Configuration=Release /p:Platform=x64";
				buildKind = L"C++ project";
			}
			else {
				std::wstring csproj = FindFirstSourceFile(buildRoot, { L".csproj" });
				if (!csproj.empty()) {
					commandLine = L"dotnet build " + QuoteArg(csproj) + L" -c Release";
					buildKind = L".NET project";
				}
			}
		}
	}

	if (commandLine.empty()) {
		status = L"No build script, solution, vcxproj or csproj found";
		return false;
	}

	DWORD exitCode = 1;
	if (!RunHiddenProcess(commandLine, buildRoot, exitCode)) {
		status = L"Failed to start " + buildKind;
		return false;
	}
	if (exitCode != 0) {
		if (exitCode == WAIT_TIMEOUT)
			status = L"Build timed out and was stopped";
		else {
			wchar_t buffer[96];
			swprintf_s(buffer, L"Build failed with exit code %lu", exitCode);
			status = buffer;
		}
		return false;
	}

	dllPath = FindBuiltAetherDll(buildRoot);
	if (dllPath.empty()) {
		status = L"Build completed, but no DLL was produced";
		return false;
	}
	if (dllPath == previousDllPath && !previousDllHash.empty() && HashFileWide(dllPath) == previousDllHash) {
		status = L"Build finished, but output DLL did not change. Check if the source folder is included in the project/build script.";
		return false;
	}
	if (!DllHasAetherExports(dllPath)) {
		status = L"Built DLL is not an Aether native plugin";
		return false;
	}

	status = L"Built and installed " + Ellipsize(std::filesystem::path(dllPath).filename().wstring(), 42);
	return true;
}

static std::map<std::wstring, std::string> g_httpUtf8Cache;
static std::mutex g_httpUtf8CacheMutex;

static bool HttpGetUtf8(const wchar_t* host, const std::wstring& path, std::string& body) {
	body.clear();
	std::wstring cacheKey = std::wstring(host ? host : L"") + L"|" + path;
	{
		std::lock_guard<std::mutex> lock(g_httpUtf8CacheMutex);
		auto cached = g_httpUtf8Cache.find(cacheKey);
		if (cached != g_httpUtf8Cache.end()) {
			body = cached->second;
			return !body.empty();
		}
	}
	HINTERNET session = WinHttpOpen(
		L"AetherGUI/" AETHERGUI_VERSION_W,
		WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
		WINHTTP_NO_PROXY_NAME,
		WINHTTP_NO_PROXY_BYPASS,
		0);
	if (!session)
		return false;

	bool ok = false;
	HINTERNET connect = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
	if (connect) {
		HINTERNET request = WinHttpOpenRequest(
			connect,
			L"GET",
			path.c_str(),
			nullptr,
			WINHTTP_NO_REFERER,
			WINHTTP_DEFAULT_ACCEPT_TYPES,
			WINHTTP_FLAG_SECURE);

		if (request) {
			LPCWSTR headers =
				L"User-Agent: AetherGUI/" AETHERGUI_VERSION_W L"\r\n"
				L"Accept: application/vnd.github+json\r\n"
				L"X-GitHub-Api-Version: 2022-11-28\r\n";

			if (WinHttpSendRequest(request, headers, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
				WinHttpReceiveResponse(request, nullptr)) {

				DWORD status = 0;
				DWORD statusSize = sizeof(status);
				WinHttpQueryHeaders(
					request,
					WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
					WINHTTP_HEADER_NAME_BY_INDEX,
					&status,
					&statusSize,
					WINHTTP_NO_HEADER_INDEX);

				if (status == 200) {
					DWORD available = 0;
					while (WinHttpQueryDataAvailable(request, &available) && available > 0) {
						std::string chunk(available, '\0');
						DWORD read = 0;
						if (!WinHttpReadData(request, &chunk[0], available, &read) || read == 0)
							break;
						chunk.resize(read);
						body += chunk;
					}
					ok = !body.empty();
				}
			}
			WinHttpCloseHandle(request);
		}
		WinHttpCloseHandle(connect);
	}

	WinHttpCloseHandle(session);
	if (ok) {
		std::lock_guard<std::mutex> lock(g_httpUtf8CacheMutex);
		if (g_httpUtf8Cache.size() > 256)
			g_httpUtf8Cache.clear();
		g_httpUtf8Cache[cacheKey] = body;
	}
	return ok;
}

// allow-list of image hosts users may pull shared backgrounds from
static bool IsTrustedImageHost(const std::wstring& url, std::wstring& host, std::wstring& path) {
	const std::wstring pre = L"https://";
	if (url.size() <= 8 || _wcsnicmp(url.c_str(), pre.c_str(), 8) != 0)
		return false;
	size_t slash = url.find(L'/', 8);
	host = (slash == std::wstring::npos) ? url.substr(8) : url.substr(8, slash - 8);
	path = (slash == std::wstring::npos) ? L"/" : url.substr(slash);
	if (host.empty() || path == L"/")
		return false;
	std::wstring lower;
	lower.reserve(host.size());
	for (wchar_t c : host) lower += (wchar_t)towlower(c);
	static const wchar_t* trusted[] = {
		L"i.imgur.com", L"imgur.com",
		L"i.ibb.co", L"ibb.co", L"imgbb.com",
		L"cdn.discordapp.com"
	};
	for (const wchar_t* t : trusted)
		if (lower == t) return true;
	return false;
}

static std::vector<std::string> JsonTreePaths(const std::string& json, bool jsonOnly = true) {
	std::vector<std::string> paths;
	std::string marker = "\"path\"";
	size_t pos = 0;
	while ((pos = json.find(marker, pos)) != std::string::npos) {
		pos = json.find(':', pos + marker.size());
		if (pos == std::string::npos) break;
		pos = json.find('"', pos + 1);
		if (pos == std::string::npos) break;
		std::string path;
		bool escaping = false;
		for (size_t i = pos + 1; i < json.size(); i++) {
			char ch = json[i];
			if (escaping) {
				path.push_back(ch);
				escaping = false;
			}
			else if (ch == '\\') {
				escaping = true;
			}
			else if (ch == '"') {
				pos = i + 1;
				break;
			}
			else {
				path.push_back(ch);
			}
		}

		if (!jsonOnly || StringEndsWithNoCase(path, ".json"))
			paths.push_back(path);
	}
	return paths;
}

static std::string JsonStringValue(const std::string& json, const char* key) {
	std::string pattern = "\"";
	pattern += key;
	pattern += "\"";

	size_t pos = json.find(pattern);
	if (pos == std::string::npos)
		return std::string();

	pos = json.find(':', pos + pattern.size());
	if (pos == std::string::npos)
		return std::string();

	pos = json.find('"', pos + 1);
	if (pos == std::string::npos)
		return std::string();

	std::string result;
	bool escaping = false;
	for (size_t i = pos + 1; i < json.size(); i++) {
		char ch = json[i];
		if (escaping) {
			switch (ch) {
			case '"': result.push_back('"'); break;
			case '\\': result.push_back('\\'); break;
			case '/': result.push_back('/'); break;
			case 'b': result.push_back('\b'); break;
			case 'f': result.push_back('\f'); break;
			case 'n': result.push_back('\n'); break;
			case 'r': result.push_back('\r'); break;
			case 't': result.push_back('\t'); break;
			default: result.push_back(ch); break;
			}
			escaping = false;
			continue;
		}
		if (ch == '\\') {
			escaping = true;
			continue;
		}
		if (ch == '"')
			break;
		result.push_back(ch);
	}
	return result;
}

static std::vector<int> ParseVersionNumbers(const std::string& version) {
	std::vector<int> numbers;
	int current = -1;
	for (char ch : version) {
		if (ch >= '0' && ch <= '9') {
			if (current < 0)
				current = 0;
			current = current * 10 + (ch - '0');
		}
		else if (current >= 0) {
			numbers.push_back(current);
			current = -1;
		}
	}
	if (current >= 0)
		numbers.push_back(current);
	return numbers;
}

static std::string NormalizeVersionString(std::string version) {
	std::transform(version.begin(), version.end(), version.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });

	std::vector<int> numbers = ParseVersionNumbers(version);
	if (numbers.empty())
		return version;

	std::string best;
	for (size_t start = 0; start < version.size(); ++start) {
		if (version[start] < '0' || version[start] > '9')
			continue;
		size_t end = start;
		int dots = 0;
		while (end < version.size() && ((version[end] >= '0' && version[end] <= '9') || version[end] == '.')) {
			if (version[end] == '.')
				dots++;
			end++;
		}
		if (dots >= 1)
			best = version.substr(start, end - start);
		start = end;
	}
	if (best.empty()) {
		for (int number : numbers) {
			if (!best.empty()) best += ".";
			best += std::to_string(number);
		}
	}
	while (!best.empty() && best.back() == '.')
		best.pop_back();
	return best;
}

static bool IsVersionNewer(const std::string& latest, const std::string& current) {
	std::string latestNormalized = NormalizeVersionString(latest);
	std::string currentNormalized = NormalizeVersionString(current);
	if (!latestNormalized.empty() && latestNormalized == currentNormalized)
		return false;

	std::vector<int> latestNumbers = ParseVersionNumbers(latestNormalized.empty() ? latest : latestNormalized);
	std::vector<int> currentNumbers = ParseVersionNumbers(currentNormalized.empty() ? current : currentNormalized);
	if (latestNumbers.empty() || currentNumbers.empty())
		return false;

	if (latestNumbers.size() < 2)
		return false;

	size_t count = std::max(latestNumbers.size(), currentNumbers.size());
	for (size_t i = 0; i < count; i++) {
		int a = i < latestNumbers.size() ? latestNumbers[i] : 0;
		int b = i < currentNumbers.size() ? currentNumbers[i] : 0;
		if (a > b) return true;
		if (a < b) return false;
	}
	return false;
}

struct ReleaseInfo {
	std::string tag;
	std::string htmlUrl;
};

static bool FetchLatestRelease(ReleaseInfo& info) {
	bool ok = false;
	HINTERNET session = WinHttpOpen(
		L"AetherGUI/" AETHERGUI_VERSION_W,
		WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
		WINHTTP_NO_PROXY_NAME,
		WINHTTP_NO_PROXY_BYPASS,
		0);
	if (!session)
		return false;

	HINTERNET connect = WinHttpConnect(session, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
	if (connect) {
		HINTERNET request = WinHttpOpenRequest(
			connect,
			L"GET",
			AETHERGUI_GITHUB_LATEST_RELEASE_API_PATH,
			nullptr,
			WINHTTP_NO_REFERER,
			WINHTTP_DEFAULT_ACCEPT_TYPES,
			WINHTTP_FLAG_SECURE);

		if (request) {
			LPCWSTR headers =
				L"User-Agent: AetherGUI/" AETHERGUI_VERSION_W L"\r\n"
				L"Accept: application/vnd.github+json\r\n"
				L"X-GitHub-Api-Version: 2022-11-28\r\n";

			if (WinHttpSendRequest(request, headers, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
				WinHttpReceiveResponse(request, nullptr)) {

				DWORD status = 0;
				DWORD statusSize = sizeof(status);
				WinHttpQueryHeaders(
					request,
					WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
					WINHTTP_HEADER_NAME_BY_INDEX,
					&status,
					&statusSize,
					WINHTTP_NO_HEADER_INDEX);

				if (status == 200) {
					std::string body;
					DWORD available = 0;
					while (WinHttpQueryDataAvailable(request, &available) && available > 0) {
						std::string chunk(available, '\0');
						DWORD read = 0;
						if (!WinHttpReadData(request, &chunk[0], available, &read) || read == 0)
							break;
						chunk.resize(read);
						body += chunk;
					}

					info.tag = JsonStringValue(body, "tag_name");
					info.htmlUrl = JsonStringValue(body, "html_url");
					ok = !info.tag.empty();
				}
			}
			WinHttpCloseHandle(request);
		}
		WinHttpCloseHandle(connect);
	}

	WinHttpCloseHandle(session);
	return ok;
}

static void StartUpdateCheck(HWND hwnd) {
	std::thread([hwnd]() {
		Sleep(1500);

		ReleaseInfo latest;
		if (!FetchLatestRelease(latest))
			return;
		if (!IsVersionNewer(latest.tag, AETHERGUI_VERSION))
			return;
		if (!IsWindow(hwnd))
			return;

		PendingUpdateInfo* info = new PendingUpdateInfo();
		info->latestTag = Utf8ToWide(latest.tag);
		info->currentVersion = AETHERGUI_VERSION_W;
		info->releaseUrl = latest.htmlUrl.empty()
			? std::wstring(AETHERGUI_GITHUB_RELEASES_URL)
			: Utf8ToWide(latest.htmlUrl);

		if (!PostMessageW(hwnd, WM_AETHER_UPDATE_AVAILABLE, 0, reinterpret_cast<LPARAM>(info))) {
			delete info;
		}
	}).detach();
}

struct MonitorEnumContext {
	std::vector<AetherApp::DisplayTarget>* targets = nullptr;
	int virtualLeft = 0;
	int virtualTop = 0;
	int index = 1;
};

static BOOL CALLBACK EnumDisplayTargetProc(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
	MonitorEnumContext* ctx = reinterpret_cast<MonitorEnumContext*>(data);
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoW(monitor, &mi))
		return TRUE;

	AetherApp::DisplayTarget target;
	target.x = (float)(mi.rcMonitor.left - ctx->virtualLeft);
	target.y = (float)(mi.rcMonitor.top - ctx->virtualTop);
	target.width = (float)(mi.rcMonitor.right - mi.rcMonitor.left);
	target.height = (float)(mi.rcMonitor.bottom - mi.rcMonitor.top);

	wchar_t label[96];
	swprintf_s(label, L"Monitor %d  %.0fx%.0f  X%+.0f Y%+.0f",
		ctx->index, target.width, target.height, target.x, target.y);
	target.label = label;

	ctx->targets->push_back(target);
	ctx->index++;
	return TRUE;
}

bool AetherApp::Initialize(HWND hwnd) {
	hWnd = hwnd;
	ResetHotkeyDefaults();
	OutputDebugStringW(L"[Aether] AetherApp::Initialize() entered\n");
	if (!renderer.Initialize(hwnd)) {
		OutputDebugStringW(L"[Aether] renderer.Initialize() FAILED\n");
		return false;
	}

	try {
		driver.OpenDebugLog();
		driver.DebugLog("APP", "AetherGUI Initialize() begin");
	}
	catch (...) {
		OutputDebugStringW(L"[Aether] OpenDebugLog threw, ignored\n");
	}

	RECT rc;
	GetClientRect(hwnd, &rc);
	OnResize((UINT)(rc.right - rc.left), (UINT)(rc.bottom - rc.top));

	driver.DebugLog("APP", "dpi: system=%.1f%% slider=%.1f%% uiScale=%.3f client=%.0fx%.0f logical=%.0fx%.0f",
		GetSystemDpiScale() * 100.0f, dpiScale.value, Theme::Runtime::UiScale,
		clientWidth, clientHeight, Theme::Runtime::WindowWidth, Theme::Runtime::WindowHeight);

	lastFrameTime = std::chrono::high_resolution_clock::now();

	sidebar.x = 0;
	sidebar.y = Theme::Size::HeaderHeight;
	sidebar.AddTab(L"Area", L"\xE774");
	sidebar.AddTab(L"Filters", L"\xE71C");
	sidebar.AddTab(L"Settings", L"\xE713");
	sidebar.AddTab(L"Console", L"\xE756");
	sidebar.AddTab(L"Diagnostics", L"\xE7C3");
	sidebar.AddTab(L"Brush", L"\xE70F");
	sidebar.AddTab(L"About", L"\xE946");

	wchar_t exePathW[MAX_PATH] = {};
	GetModuleFileNameW(NULL, exePathW, MAX_PATH);
	std::wstring exeDirW(exePathW);
	size_t lastSlashW = exeDirW.find_last_of(L'\\');
	if (lastSlashW != std::wstring::npos) {
		exeDirW = exeDirW.substr(0, lastSlashW + 1);
	}
	servicePath = exeDirW + L"AetherService.exe";
	std::wstring serviceCandidates[] = {
		servicePath,
		exeDirW + L"..\\..\\x64\\Release\\AetherService.exe",
		exeDirW + L"..\\..\\AetherService\\x64\\Release\\AetherService.exe",
		exeDirW + L"..\\..\\..\\x64\\Release\\AetherService.exe",
		exeDirW + L"..\\..\\..\\AetherService\\x64\\Release\\AetherService.exe",
		exeDirW + L"..\\x64\\Release\\AetherService.exe"
	};
	for (const auto& candidate : serviceCandidates) {
		if (FileExistsWide(candidate)) {
			servicePath = candidate;
			break;
		}
	}

	{
		int cb = WideCharToMultiByte(CP_UTF8, 0, servicePath.c_str(), -1, nullptr, 0, nullptr, nullptr);
		std::string utf8(cb > 0 ? cb - 1 : 0, '\0');
		if (cb > 0)
			WideCharToMultiByte(CP_UTF8, 0, servicePath.c_str(), -1, utf8.data(), cb, nullptr, nullptr);
		driver.DebugLog("APP", "Resolved AetherService path: '%s' (exists=%d)",
			utf8.c_str(), FileExistsWide(servicePath) ? 1 : 0);
	}

	startStopBtn.Layout(0, 0, 100, 30, L"Start", true);

	srand((unsigned)GetTickCount());
	for (int i = 0; i < MAX_STARS; i++) stars[i].active = false;
	twinkleStarsInitialized = false;
	starSpawnTimer = 1.0f + (rand() % 300) / 100.0f;

	RefreshDetectedScreen();

	InitControls();
	EnsureConfigDirectory();
	RefreshConfigFiles();
	AutoLoadConfig();
	InstallActionHotkeyHook();
	if (!CheckVCRedist()) runtimeMissingModalOpen = true;
	ApplyDpiScale();
	driver.DebugLog("APP", "dpi final: system=%.1f%% slider=%.1f%% uiScale=%.3f client=%.0fx%.0f logical=%.0fx%.0f",
		GetSystemDpiScale() * 100.0f, dpiScale.value, Theme::Runtime::UiScale,
		clientWidth, clientHeight, Theme::Runtime::WindowWidth, Theme::Runtime::WindowHeight);
	InitializeSettingsUndo();
	StartUpdateCheck(hWnd);

	vmultiCheckDone = true;
	{
		GUID hidGuid;
		HidD_GetHidGuid(&hidGuid);
		HDEVINFO devInfo = SetupDiGetClassDevs(&hidGuid, NULL, 0, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
		vmultiInstalled = false;
		if (devInfo != INVALID_HANDLE_VALUE) {
			SP_DEVICE_INTERFACE_DATA ifData;
			ifData.cbSize = sizeof(ifData);
			for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(devInfo, NULL, &hidGuid, idx, &ifData); idx++) {
				DWORD size = 0;
				SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, NULL, 0, &size, NULL);
				if (size > 0) {
					auto detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)malloc(size);
					detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
					if (SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, detail, size, NULL, NULL)) {
						HANDLE h = CreateFileW(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
						if (h != INVALID_HANDLE_VALUE) {
							HIDD_ATTRIBUTES attr = {};
							attr.Size = sizeof(attr);
							if (HidD_GetAttributes(h, &attr) && attr.VendorID == 0x00FF && attr.ProductID == 0xBACC) {
								vmultiInstalled = true;
							}
							CloseHandle(h);
						}
					}
					free(detail);
				}
				if (vmultiInstalled) break;
			}
			SetupDiDestroyDeviceInfoList(devInfo);
		}
	}

	autoStartAttempted = true;
	driver.DebugLog("APP", "VMulti installed: %d (Windows Ink mode %s)",
		vmultiInstalled ? 1 : 0,
		vmultiInstalled ? "available" : "unavailable - install VMulti or stay on Absolute/Relative/SendInput");

	StartDriverService();
	return true;
}

void AetherApp::Shutdown() {
	if (bgReadThread.joinable()) bgReadThread.join();
	driver.Stop();
	renderer.Shutdown();
}

void AetherApp::InitControls() {
	float cx = Theme::Size::SidebarWidth + Theme::Size::Padding;
	float cw = Theme::Runtime::WindowWidth - Theme::Size::SidebarWidth - Theme::Size::Padding * 2;
	float hw = (cw - Theme::Size::Padding) * 0.5f;

	area.tabletWidth.Layout(cx, 0, hw, L"Tablet Width (mm)", 1, 300, 76.2f, L"Width of the active tablet area in mm");
	area.tabletHeight.Layout(cx, 0, hw, L"Tablet Height (mm)", 1, 200, 47.625f, L"Height of the active tablet area in mm");
	area.tabletX.Layout(cx, 0, hw, L"Center X (mm)", 0.01f, 200, 76.0f, L"Horizontal center position of the area");
	area.tabletY.Layout(cx, 0, hw, L"Center Y (mm)", 0.01f, 200, 47.5f, L"Vertical center position of the area");
	area.screenWidth.Layout(cx + hw + Theme::Size::Padding, 0, hw, L"Screen Width (px)", 100, 7680, detectedScreenW, L"Width of the screen mapping area in pixels");
	area.screenHeight.Layout(cx + hw + Theme::Size::Padding, 0, hw, L"Screen Height (px)", 100, 4320, detectedScreenH, L"Height of the screen mapping area in pixels");
	area.screenX.Layout(cx + hw + Theme::Size::Padding, 0, hw, L"Screen X", 0, 7680, 0, L"Horizontal offset for multi-monitor setups");
	area.screenY.Layout(cx + hw + Theme::Size::Padding, 0, hw, L"Screen Y", 0, 4320, 0, L"Vertical offset for multi-monitor setups");
	area.rotation.Layout(cx, 0, cw, L"Rotation", -180, 180, 0, L"Rotate the tablet area in degrees");
	area.aspectRatio.Layout(cx, 0, hw, L"Aspect Ratio", 0.50f, 3.00f, Clamp(detectedScreenW / detectedScreenH, 0.50f, 3.00f), L"Target tablet area proportion when Aspect Ratio is enabled");
	area.aspectRatio.format = L"%.3f";
	area.customValues.Layout(cx, 0, L"Custom Values", L"Show advanced position controls");
	area.customValues.value = false;
	area.autoCenter.Layout(cx, 0, L"Auto Center", L"Keep the screen area centered when resolution values change");
	area.autoCenter.value = true;
	area.lockAspect.Layout(cx, 0, L"Aspect Ratio", L"Keep tablet area at the selected proportion");

	filters.smoothingEnabled.Layout(cx, 0, L"Smoothing", L"Low-pass filter to reduce cursor jitter");
	filters.smoothingLatency.Layout(cx, 0, hw, L"Latency (ms)", 0, 100, 2, L"Time to reach target position. Higher = smoother but more lag");
	filters.smoothingInterval.Layout(cx + hw + 16, 0, hw, L"Interval (ms)", 1, 16, 2, L"Derived from Latency (half its value, clamped 1..16). Sent to driver as SmoothingInterval.");
	filters.antichatterEnabled.Layout(cx, 0, L"Antichatter", L"Suppresses opposite-direction micro-jitter while the pen rests or moves slowly. Lives under Smoothing.");
	filters.antichatterStrength.Layout(cx, 0, hw, L"Strength", 0.0f, 1.0f, 0.3f, L"How aggressively micro-jitter is suppressed. 0..1 in 0.1 steps. Pairs with Multiplier.");
	filters.antichatterMultiplier.Layout(cx + hw + 16, 0, hw, L"Multiplier", 0.0f, 5.0f, 1.0f, L"Overall scaling of the weight curve.");


	filters.noiseEnabled.Layout(cx, 0, L"Noise Reduction", L"Average recent positions to smooth out sensor noise");
	filters.noiseBuffer.Layout(cx, 0, hw, L"Buffer (packets)", 1, 50, 10, L"Number of recent positions to average. Higher = smoother but more lag");
	filters.noiseBuffer.format = L"%.0f";
	filters.noiseThreshold.Layout(cx + hw + 16, 0, hw, L"Threshold (mm)", 0, 20, 0.5f, L"Ignore movements smaller than this distance");
	filters.noiseIterations.Layout(cx, 0, hw, L"Iterations", 1, 50, 10, L"Number of averaging passes. More = heavier smoothing");
	filters.noiseIterations.format = L"%.0f";

	filters.reconStrength.Layout(cx, 0, hw, L"Strength", 0.0f, 1.0f, 0.3f, L"Latency compensation lead. 0 = off, 1 = max prediction. Smoothstep-curved so 0.3-0.5 is the sweet spot.");
	filters.reconSmooth.Layout(cx + hw + 16, 0, hw, L"Smoothing", 0.0f, 1.0f, 0.5f, L"Velocity smoothing for the reconstruction. Higher = steadier but laggier.");
	filters.reconReverseEma.Layout(cx, 0, hw, L"Reverse EMA", 0.001f, 1.0f, 1.0f, L"Strips hardware EMA. 1.0 = off. Lower = more aggressive.");

	filters.predictionEnabled.Layout(cx, 0, L"Predictive Follow", L"Standalone position prediction filter. Extrapolates cursor ahead by velocity. High values cause overshoot and instability.");
	filters.predictionStrength.Layout(cx, 0, hw, L"Strength", 0.0f, 5.0f, 1.1f, L"How far ahead to predict. 0 = off. High values overshoot and draw past the target.");
	filters.predictionSharpness.Layout(cx + hw + 16, 0, hw, L"Sharpness", 0.0f, 5.0f, 1.0f, L"How quickly the prediction responds. Lower = smoother/laggier, higher = snappier but jittery.");

	filters.reconstructorEnabled.Layout(cx, 0, L"Path Reconstruction", L"Latency compensation: predicts where the cursor should be. High values may cause instability.");
	filters.jitterStabEnabled.Layout(cx, 0, L"Stabilizer", L"Stops the cursor shaking while the pen rests, with zero added lag during movement. Great paired with lag removal / interpolation.");
	filters.jitterStabRadius.Layout(cx, 0, hw, L"Radius (mm)", 0.0f, 1.0f, 0.1f, L"Size of the held dead-zone. Noise smaller than this is absorbed while the pen is slow.");
	filters.jitterStabRadius.format = L"%.2f";
	filters.jitterStabRelease.Layout(cx + hw + 16, 0, hw, L"Release Speed (mm/s)", 1.0f, 200.0f, 15.0f, L"Above this pen speed the stabilizer fully releases (1:1 tracking, no lag).");
	filters.jitterStabRelease.format = L"%.0f";

	filters.lazyMouseEnabled.Layout(cx, 0, L"Rope Smoothing", L"Drawing tool: the cursor trails the pen by a fixed rope length, smoothing out hand jitter for clean strokes. Turn off for osu!. Only affects position.");
	filters.lazyMouseRadius.Layout(cx, 0, hw, L"Rope Radius (mm)", 0.0f, 50.0f, 3.0f, L"How far the pen must travel before the cursor starts moving. Larger = smoother but laggier lines.");
	filters.lazyMouseRadius.format = L"%.2f";
	filters.lazyMouseSmooth.Layout(cx + hw + 16, 0, hw, L"Glide", 0.0f, 0.95f, 0.5f, L"Extra trailing glide on top of the rope. 0 = pure rope, higher = softer, laggier lines.");
	filters.lazyMouseSmooth.format = L"%.2f";
	filters.temporalEnabled.Layout(cx, 0, L"Temporal Resampler", L"Kalman-based resampler: predicts, smooths, and removes hardware EMA. Mutually exclusive with Reconstructor.");
	filters.temporalPrediction.Layout(cx, 0, hw, L"Prediction Ratio", 0.0f, 1.0f, 0.5f, L"0 = no prediction (one report of latency), 0.5 = balanced, 1.0 = full prediction (no added latency).");
	filters.temporalSmoothing.Layout(cx + hw + 16, 0, hw, L"Smoothing (ms)", 0.0f, 50.0f, 0.0f, L"Hawku-style EMA smoothing latency. 0 = off.");
	filters.temporalReverseEma.Layout(cx, 0, hw, L"Reverse EMA", 0.001f, 1.0f, 1.0f, L"Strips hardware EMA applied by tablet firmware. 1.0 = off. Lower = strip more. Tune to your tablet: too low = noise returns, too high = sluggish.");
	filters.temporalFollow.Layout(cx + hw + 16, 0, hw, L"Follow (mm)", 0.0f, 5.0f, 0.0f, L"Cursor trailing radius. 0 = off. Adds a smoothstep follow behind the pen.");
	filters.pressureCurveEnabled.Layout(cx, 0, L"Pressure Curve", L"Remaps pen pressure via a power (gamma) curve. Exponent < 1 = firmer, easier to reach full pressure. > 1 = softer, needs more force. For drawing.");
	filters.pressureExponent.Layout(cx, 0, hw, L"Exponent", 0.1f, 4.0f, 1.0f, L"Power applied to normalized pressure. 1.0 = linear (no change). 0.5 = firmer, 2.0 = softer.");
	filters.pressureExponent.format = L"%.2f";
	filters.pressureMin.Layout(cx, 0, hw * 0.5f, L"Floor", 0.0f, 0.95f, 0.0f, L"Minimum output pressure (baseline when pen is touching).");
	filters.pressureMin.format = L"%.2f";
	filters.pressureMax.Layout(cx + hw * 0.5f + 16, 0, hw * 0.5f, L"Ceiling", 0.05f, 1.0f, 1.0f, L"Maximum output pressure.");
	filters.pressureMax.format = L"%.2f";


	outputMode.AddOption(L"Absolute",
		L"Standard absolute mapping through Windows SendInput. Compatible with "
		L"everything; small SendInput coalescing window adds ~0.1-0.3 ms.");
	outputMode.AddOption(L"Relative",
		L"Mouse-style relative movement. Tablet area is ignored, only rotation "
		L"and sensitivity apply. Useful for desktop work, not for osu!.");
	outputMode.AddOption(L"Windows Ink",
		L"Pen digitizer report through VMulti. Pressure and tilt go to apps that "
		L"support Windows Ink (drawing software, OneNote). Requires VMulti.");
	outputMode.AddOption(L"Raw Absolute",
		L"Direct VMulti absolute report. Bypasses SendInput; lowest latency for "
		L"games using Raw Input. In osu!: enable Raw Input + Map absolute raw "
		L"input to the osu! window, set Sensitivity 1.00x. Requires VMulti.");
	outputMode.selected = 0;

	dpiScale.Layout(cx, 0, cw, L"DPI Scale (%)", 75.0f, 200.0f, Clamp(GetSystemDpiScale() * 100.0f, 75.0f, 200.0f), L"Scale the interface for high-DPI and custom resolution setups");
	bgImageOpacity.Layout(cx, 0, cw, L"Image Opacity (%)", 5.0f, 60.0f, 16.0f, L"Visibility of the background image over the interface");
	dpiScale.format = L"%.0f";

	const wchar_t* btnOpts[] = { L"Disable", L"Mouse 1", L"Mouse 2", L"Mouse 3", L"Mouse 4", L"Mouse 5", L"Mouse Wheel", L"Custom" };
	buttonTip.Layout(cx, 0, hw, L"Pen Tip", L"Action when pen tip touches the tablet");
	buttonBottom.Layout(cx, 0, hw, L"Bottom Button", L"Action for the lower pen barrel button");
	buttonTop.Layout(cx, 0, hw, L"Top Button", L"Action for the upper pen barrel button");
	for (int i = 0; i < 8; i++) {
		buttonTip.AddOption(btnOpts[i]);
		buttonBottom.AddOption(btnOpts[i]);
		buttonTop.AddOption(btnOpts[i]);
	}
	buttonTip.selected = 1;
	buttonBottom.selected = 2;
	buttonTop.selected = 3;

	forceFullArea.Layout(cx, 0, L"Force Full Area", L"Use entire tablet surface");
	areaClipping.Layout(cx, 0, L"Area Clipping", L"Clip cursor to screen area bounds");
	areaClipping.value = true;
	areaLimiting.Layout(cx, 0, L"Area Limiting", L"Block input outside tablet area entirely");
	areaLimiting.value = false;
	unlockAreaBounds.Layout(cx, 0, L"Unlock Area Bounds", L"Let the tablet and screen area move outside the physical tablet / display bounds (for playfields that extend past the edge)");
	unlockAreaBounds.value = false;

	tipThreshold.Layout(cx, 0, hw, L"Tip Threshold (%)", 0, 100, 1, L"Pressure needed to register a click. 0 = any touch, higher = harder press");
	tipThreshold.format = L"%.0f";

	overclockEnabled.Layout(cx, 0, L"Interpolation", L"Interpolates extra output points between native tablet reports via a boosted timer. This is not a true USB polling overclock.");
	overclockHz.Layout(cx, 0, hw, L"Target Rate (Hz)", 100, 2000, 1000, L"Target timer frequency. Higher = smoother, more CPU. Capped at 2000 Hz (0.5 ms tick) \u2014 real tablets rarely poll faster, and higher rates can starve the game thread.");
	overclockHz.format = L"%.0f";
	penRateLimitEnabled.Layout(cx, 0, L"Report Rate Cap", L"Cap outgoing pen reports for tablets that feel too smooth at high Hz");
	penRateLimitHz.Layout(cx, 0, hw, L"Limit Rate (Hz)", 30, 1000, 133, L"Output report cap \u2014 only LOWERS the rate (drops extra reports). To RAISE a slow tablet's rate, use Interpolation instead. Example: 133 Hz gives Gaomon a Wacom-like cadence.");
	penRateLimitHz.format = L"%.0f";

	rateMode.optionCount = 0;
	rateMode.AddOption(L"Off", L"Pass pen reports through at the tablet's native rate.");
	rateMode.AddOption(L"Interpolation", L"Raise the output rate: a high-res timer interpolates extra points between native reports. Best for slow tablets.");
	rateMode.AddOption(L"Rate Limit", L"Lower the output rate: drop extra reports to a target cadence. Best for tablets that feel too smooth at high Hz.");
	rateMode.selected = 0;

	saveConfigBtn.Layout(0, 0, 100, 28, L"Save Config", false, L"Save all current settings to disk");
	loadConfigBtn.Layout(0, 0, 100, 28, L"Load Config", false, L"Reload settings from the saved config file");
	installPluginBtn.Layout(0, 0, 100, 28, L"Install DLL", false, L"Install a native Aether plugin DLL");
	installSourcePluginBtn.Layout(0, 0, 120, 28, L"Build Source", false, L"Build an Aether plugin source folder and install the produced DLL");
	reloadPluginBtn.Layout(0, 0, 100, 28, L"Reload", false, L"Reload native Aether plugins");
	listPluginBtn.Layout(0, 0, 100, 28, L"List", false, L"Open plugin manager");
	pluginManagerInstallBtn.Layout(0, 0, 120, 28, L"Install DLL", true, L"Install a native Aether plugin DLL");
	pluginManagerInstallSourceBtn.Layout(0, 0, 120, 28, L"Build Source", false, L"Build an Aether plugin source folder and install the produced DLL");
	pluginManagerRefreshBtn.Layout(0, 0, 120, 28, L"Refresh", false, L"Reload installed plugin filters");
	pluginManagerDeleteBtn.Layout(0, 0, 120, 28, L"Uninstall", false, L"Remove the selected plugin");
	pluginManagerCloseBtn.Layout(0, 0, 120, 28, L"Close", false, L"Close plugin manager");
	pluginManagerSourceBtn.Layout(0, 0, 120, 28, L"Source", false, L"Switch repository source");
	pluginManagerSourceCodeBtn.Layout(0, 0, 120, 28, L"Source Code", false, L"Open selected plugin source code");
	pluginManagerWikiBtn.Layout(0, 0, 120, 28, L"Wiki", false, L"Open selected plugin wiki");
	pluginManagerApplySourceBtn.Layout(0, 0, 120, 28, L"Apply", true, L"Apply repository source");
	pluginManagerCancelSourceBtn.Layout(0, 0, 120, 28, L"Cancel", false, L"Cancel source changes");
	pluginManagerInstallRepoBtn.Layout(0, 0, 120, 28, L"Install", true, L"Install selected repository plugin when native Aether port is available");
	updateOpenBtn.Layout(0, 0, 140, 30, L"Open Release", true, L"Open the latest GitHub release page");
	updateLaterBtn.Layout(0, 0, 100, 30, L"Later", false, L"Close this update notification");
	pluginRepoOwnerInput.Layout(0, 0, 240, L"Owner");
	pluginRepoNameInput.Layout(0, 0, 240, L"Name");
	pluginRepoRefInput.Layout(0, 0, 240, L"Ref");
	pluginManagerTab = 0;
	wcscpy_s(pluginRepoOwnerInput.buffer, pluginRepoOwner.c_str());
	pluginRepoOwnerInput.cursor = (int)pluginRepoOwner.length();
	wcscpy_s(pluginRepoNameInput.buffer, pluginRepoName.c_str());
	pluginRepoNameInput.cursor = (int)pluginRepoName.length();
	wcscpy_s(pluginRepoRefInput.buffer, pluginRepoRef.c_str());
	pluginRepoRefInput.cursor = (int)pluginRepoRef.length();

	consoleInput.Layout(cx, 0, cw, L"Type command...");

	accentPicker.Layout(cx, 0, cw * 0.5f);
	accentPicker.SetRGB(Theme::Custom::AccentR, Theme::Custom::AccentG, Theme::Custom::AccentB);

	aether.enabled.Layout(cx, 0, L"Aether Glide", L"Adaptive multi-stage filter pipeline");
	aether.stabilizerEnabled.Layout(cx, 0, L"Stabilizer", L"Speed-adaptive smoothing: heavy at low speed, light at high speed.");
	aether.stabilizerStability.Layout(cx, 0, hw, L"Stability", 0.01f, 10.0f, 1.0f, L"Smoothing at low speeds");
	aether.stabilizerSensitivity.Layout(cx + hw + 16, 0, hw, L"Sensitivity", 0.001f, 0.1f, 0.015f, L"Response to fast movement");
	aether.stabilizerSensitivity.format = L"%.4f";
	aether.snappingEnabled.Layout(cx, 0, L"Dynamic Snapping", L"Zero lag during fast aim snaps");
	aether.snappingInner.Layout(cx, 0, hw, L"Snap Radius (Min)", 0.0f, 5.0f, 0.5f, L"Area where smoothing is strongest");
	aether.snappingOuter.Layout(cx + hw + 16, 0, hw, L"Snap Radius (Max)", 0.5f, 20.0f, 3.0f, L"Beyond this smoothing is disabled");


	uiThemeCount = 12;
	uiThemeDefaults[0]  = &Theme::Themes::Midnight;
	uiThemeDefaults[1]  = &Theme::Themes::Abyss;
	uiThemeDefaults[2]  = &Theme::Themes::Nord;
	uiThemeDefaults[3]  = &Theme::Themes::Void;
	uiThemeDefaults[4]  = &Theme::Themes::Rose;
	uiThemeDefaults[5]  = &Theme::Themes::Ember;
	uiThemeDefaults[6]  = &Theme::Themes::Matcha;
	uiThemeDefaults[7]  = &Theme::Themes::Lavender;
	uiThemeDefaults[8]  = &Theme::Themes::Snow;
	uiThemeDefaults[9]  = &Theme::Themes::Linen;
	uiThemeDefaults[10] = &Theme::Themes::Frost;
	uiThemeDefaults[11] = &Theme::Themes::Blossom;
	for (int i = 0; i < uiThemeCount; i++) {
		uiThemes[i] = *uiThemeDefaults[i];
	}

	// file themes from themes/*.json next to the exe
	int fileThemeCount = Theme::LoadThemesFromExeFolder();
	if (fileThemeCount > 0)
		driver.DebugLog("THEME", "file themes loaded: %d (first: %S)", fileThemeCount, Theme::FileThemes[0].name);
	for (int i = 0; i < fileThemeCount && uiThemeCount < MAX_THEMES; i++) {
		// update-in-place: a re-exported theme with the same name replaces the old one
		int existing = -1;
		for (int j = 0; j < uiThemeCount; j++) {
			if (_wcsicmp(uiThemes[j].name, Theme::FileThemes[i].name) == 0) { existing = j; break; }
		}
		if (existing >= 0) {
			uiThemes[existing] = Theme::FileThemes[i];
			Theme::StableThemeDefaults.push_back(Theme::FileThemes[i]);
			uiThemeDefaults[existing] = &Theme::StableThemeDefaults.back();
			themeEdited[existing] = false;
		} else {
			uiThemes[uiThemeCount] = Theme::FileThemes[i];
			Theme::StableThemeDefaults.push_back(Theme::FileThemes[i]);
			uiThemeDefaults[uiThemeCount] = &Theme::StableThemeDefaults.back();
			themeEdited[uiThemeCount] = false;
			uiThemeCount++;
		}
	}
	currentTheme = 0;
	editingTheme = -1;
	editingSlot = -1;
	slotPicker.Layout(0, 0, 180);
	slotHexInput.Layout(0, 0, 100, L"#000000");

	hexColorInput.Layout(cx, 0, 100, L"#7F9BD4");
	{
		wchar_t hexBuf[16];
		swprintf_s(hexBuf, L"#%02X%02X%02X",
			(int)(Theme::Custom::AccentR * 255),
			(int)(Theme::Custom::AccentG * 255),
			(int)(Theme::Custom::AccentB * 255));
		wcscpy_s(hexColorInput.buffer, hexBuf);
		hexColorInput.cursor = (int)wcslen(hexBuf);
	}

	visualizerToggle.Layout(cx, 0, L"Input Visualizer", L"Show pen trail overlay on tablet area");
	themeReloadBtn.Layout(0, 0, 120, 28, L"Reload Themes", false);
	themeReloadBtn.tooltip = L"Re-read themes/*.json - updated files replace themes with the same name";

}

void AetherApp::CaptureSettingsSnapshot(SettingsSnapshot& snapshot) const {
	snapshot.sliders.clear();
	snapshot.ints.clear();
	snapshot.toggles.clear();

	auto slider = [&](const Slider& control) { snapshot.sliders.push_back(control.value); };
	auto toggle = [&](const Toggle& control) { snapshot.toggles.push_back(control.value); };

	slider(area.tabletWidth); slider(area.tabletHeight); slider(area.tabletX); slider(area.tabletY);
	slider(area.screenWidth); slider(area.screenHeight); slider(area.screenX); slider(area.screenY);
	slider(area.rotation); slider(area.aspectRatio);
	slider(tipThreshold); slider(overclockHz); slider(penRateLimitHz); slider(dpiScale);
	slider(filters.smoothingLatency); slider(filters.smoothingInterval);
	slider(filters.antichatterStrength); slider(filters.antichatterMultiplier);
	slider(filters.noiseBuffer); slider(filters.noiseThreshold); slider(filters.noiseIterations);
	slider(filters.reconStrength); slider(filters.reconSmooth); slider(filters.reconReverseEma);
	slider(filters.predictionStrength); slider(filters.predictionSharpness);
	slider(filters.jitterStabRadius); slider(filters.jitterStabRelease);
	slider(filters.lazyMouseRadius); slider(filters.lazyMouseSmooth);
	slider(filters.pressureExponent); slider(filters.pressureMin); slider(filters.pressureMax);
	slider(aether.stabilizerStability); slider(aether.stabilizerSensitivity); slider(aether.snappingInner); slider(aether.snappingOuter);
	slider(filters.temporalPrediction); slider(filters.temporalSmoothing); slider(filters.temporalReverseEma); slider(filters.temporalFollow);
	snapshot.sliders.push_back(Theme::Custom::AccentR);
	snapshot.sliders.push_back(Theme::Custom::AccentG);
	snapshot.sliders.push_back(Theme::Custom::AccentB);

	toggle(area.customValues); toggle(area.autoCenter); toggle(area.lockAspect);
	toggle(forceFullArea); toggle(areaClipping); toggle(areaLimiting); toggle(unlockAreaBounds);
	toggle(overclockEnabled); toggle(penRateLimitEnabled);
	toggle(filters.smoothingEnabled); toggle(filters.antichatterEnabled); toggle(filters.noiseEnabled); toggle(filters.reconstructorEnabled); toggle(filters.jitterStabEnabled); toggle(filters.temporalEnabled); toggle(filters.predictionEnabled);
	toggle(filters.lazyMouseEnabled); toggle(filters.pressureCurveEnabled);
	toggle(aether.enabled); toggle(aether.stabilizerEnabled); toggle(aether.snappingEnabled);
	toggle(visualizerToggle);

	snapshot.ints.push_back(outputMode.selected);
	snapshot.ints.push_back(buttonTip.selected);
	snapshot.ints.push_back(buttonBottom.selected);
	snapshot.ints.push_back(buttonTop.selected);
	snapshot.ints.push_back(currentTheme);
	snapshot.ints.push_back(particleStyle);
	snapshot.ints.push_back(selectedDisplayTarget);
}

bool AetherApp::SettingsSnapshotsEqual(const SettingsSnapshot& a, const SettingsSnapshot& b) const {
	if (a.sliders.size() != b.sliders.size() || a.ints != b.ints || a.toggles != b.toggles)
		return false;
	for (size_t i = 0; i < a.sliders.size(); i++) {
		if (fabsf(a.sliders[i] - b.sliders[i]) > 0.0005f)
			return false;
	}
	return true;
}

void AetherApp::ApplySettingsSnapshot(const SettingsSnapshot& snapshot) {
	size_t s = 0, t = 0, n = 0;
	float snapshotAccentR = Theme::Custom::AccentR;
	float snapshotAccentG = Theme::Custom::AccentG;
	float snapshotAccentB = Theme::Custom::AccentB;
	auto setSlider = [&](Slider& control) {
		if (s >= snapshot.sliders.size()) return;
		control.value = Clamp(snapshot.sliders[s++], control.minVal, control.maxVal);
		control.animValue = control.value;
		control.editMode = false;
	};
	auto setToggle = [&](Toggle& control) {
		if (t >= snapshot.toggles.size()) return;
		control.value = snapshot.toggles[t++];
		control.animT = control.value ? 1.0f : 0.0f;
	};
	auto nextInt = [&]() -> int {
		if (n >= snapshot.ints.size()) return 0;
		return snapshot.ints[n++];
	};

	setSlider(area.tabletWidth); setSlider(area.tabletHeight); setSlider(area.tabletX); setSlider(area.tabletY);
	setSlider(area.screenWidth); setSlider(area.screenHeight); setSlider(area.screenX); setSlider(area.screenY);
	setSlider(area.rotation); setSlider(area.aspectRatio);
	setSlider(tipThreshold); setSlider(overclockHz); setSlider(penRateLimitHz); setSlider(dpiScale);
	setSlider(filters.smoothingLatency); setSlider(filters.smoothingInterval);
	setSlider(filters.antichatterStrength); setSlider(filters.antichatterMultiplier);
	setSlider(filters.noiseBuffer); setSlider(filters.noiseThreshold); setSlider(filters.noiseIterations); setSlider(filters.reconStrength); setSlider(filters.reconSmooth); setSlider(filters.reconReverseEma);
	setSlider(filters.predictionStrength); setSlider(filters.predictionSharpness);
	setSlider(filters.jitterStabRadius); setSlider(filters.jitterStabRelease);
	setSlider(filters.lazyMouseRadius); setSlider(filters.lazyMouseSmooth);
	setSlider(filters.pressureExponent); setSlider(filters.pressureMin); setSlider(filters.pressureMax);
	setSlider(aether.stabilizerStability); setSlider(aether.stabilizerSensitivity); setSlider(aether.snappingInner); setSlider(aether.snappingOuter); setSlider(filters.temporalPrediction); setSlider(filters.temporalSmoothing); setSlider(filters.temporalReverseEma); setSlider(filters.temporalFollow);
	if (s + 2 < snapshot.sliders.size()) {
		snapshotAccentR = Clamp(snapshot.sliders[s++], 0.0f, 1.0f);
		snapshotAccentG = Clamp(snapshot.sliders[s++], 0.0f, 1.0f);
		snapshotAccentB = Clamp(snapshot.sliders[s++], 0.0f, 1.0f);
	}

	setToggle(area.customValues); setToggle(area.autoCenter); setToggle(area.lockAspect);
	setToggle(forceFullArea); setToggle(areaClipping); setToggle(areaLimiting); setToggle(unlockAreaBounds);
	setToggle(overclockEnabled); setToggle(penRateLimitEnabled);
	setToggle(filters.smoothingEnabled); setToggle(filters.antichatterEnabled); setToggle(filters.noiseEnabled); setToggle(filters.reconstructorEnabled); setToggle(filters.jitterStabEnabled); setToggle(filters.temporalEnabled); setToggle(filters.predictionEnabled);
	setToggle(filters.lazyMouseEnabled); setToggle(filters.pressureCurveEnabled);
	setToggle(aether.enabled); setToggle(aether.stabilizerEnabled); setToggle(aether.snappingEnabled);
	setToggle(visualizerToggle);

	outputMode.selected = (int)Clamp((float)nextInt(), 0.0f, (float)std::max(0, outputMode.optionCount - 1));
	buttonTip.selected = (int)Clamp((float)nextInt(), 0.0f, (float)std::max(0, buttonTip.optionCount - 1));
	buttonBottom.selected = (int)Clamp((float)nextInt(), 0.0f, (float)std::max(0, buttonBottom.optionCount - 1));
	buttonTop.selected = (int)Clamp((float)nextInt(), 0.0f, (float)std::max(0, buttonTop.optionCount - 1));
	currentTheme = (int)Clamp((float)nextInt(), 0.0f, (float)std::max(0, uiThemeCount - 1));
	particleStyle = (int)Clamp((float)nextInt(), 0.0f, 3.0f);
	if (!displayTargets.empty())
		selectedDisplayTarget = (int)Clamp((float)nextInt(), 0.0f, (float)((int)displayTargets.size() - 1));

	if (currentTheme >= 0 && currentTheme < uiThemeCount) {
		Theme::ApplyTheme(uiThemes[currentTheme]);
		if (hWnd) { extern void ApplyAetherWindowTheme(HWND); ApplyAetherWindowTheme(hWnd); }
	}
	Theme::Custom::SetAccent(snapshotAccentR, snapshotAccentG, snapshotAccentB);
	accentPicker.SetRGB(Theme::Custom::AccentR, Theme::Custom::AccentG, Theme::Custom::AccentB);
	ApplyDpiScale();
	ClampScreenArea();
	ApplyAspectLock(false);
}

void AetherApp::TrackSettingsUndo() {
	if (applyingUndo)
		return;

	SettingsSnapshot current;
	CaptureSettingsSnapshot(current);
	if (!hasSettingsSnapshot) {
		lastSettingsSnapshot = current;
		hasSettingsSnapshot = true;
		return;
	}
	if (SettingsSnapshotsEqual(lastSettingsSnapshot, current))
		return;

	undoStack.push_back(lastSettingsSnapshot);
	if (undoStack.size() > 80)
		undoStack.erase(undoStack.begin());
	lastSettingsSnapshot = current;
}

void AetherApp::PushUndoCheckpoint() {
	SettingsSnapshot current;
	CaptureSettingsSnapshot(current);
	if (!hasSettingsSnapshot) {
		lastSettingsSnapshot = current;
		hasSettingsSnapshot = true;
		return;
	}

	if (undoStack.empty() || !SettingsSnapshotsEqual(undoStack.back(), current)) {
		undoStack.push_back(current);
		if (undoStack.size() > 80)
			undoStack.erase(undoStack.begin());
	}
	lastSettingsSnapshot = current;
}

void AetherApp::InitializeSettingsUndo() {
	undoStack.clear();
	CaptureSettingsSnapshot(lastSettingsSnapshot);
	hasSettingsSnapshot = true;
}

void AetherApp::UndoLastSettingsChange() {
	if (undoStack.empty())
		return;

	SettingsSnapshot snapshot = undoStack.back();
	undoStack.pop_back();
	applyingUndo = true;
	ApplySettingsSnapshot(snapshot);
	ApplyAllSettings();
	AutoSaveConfig();
	applyingUndo = false;
	lastSettingsSnapshot = snapshot;
	hasSettingsSnapshot = true;
}

bool AetherApp::IsTextEditingActive() const {
	if (slotHexInput.focused || hexColorInput.focused || consoleInput.focused)
		return true;

	const Slider* sliders[] = {
		&area.tabletWidth, &area.tabletHeight, &area.tabletX, &area.tabletY,
		&area.screenWidth, &area.screenHeight, &area.screenX, &area.screenY,
		&area.rotation, &area.aspectRatio, &dpiScale, &tipThreshold, &overclockHz, &penRateLimitHz,
		&filters.smoothingLatency, &filters.smoothingInterval,
		&filters.antichatterStrength, &filters.antichatterMultiplier,
		&filters.noiseBuffer, &filters.noiseThreshold, &filters.noiseIterations,
		&filters.reconStrength, &filters.reconSmooth, &filters.reconReverseEma,
		&filters.predictionStrength, &filters.predictionSharpness,
		&filters.lazyMouseRadius, &filters.lazyMouseSmooth, &filters.pressureExponent, &filters.pressureMin, &filters.pressureMax,
		&aether.stabilizerStability, &aether.stabilizerSensitivity,
	};
	for (const Slider* slider : sliders) {
		if (slider->editMode)
			return true;
	}
	return false;
}

bool AetherApp::FocusNextEditableRow(bool reverse) {
	std::vector<Slider*> rows;
	auto add = [&](Slider& slider) { rows.push_back(&slider); };

	switch (sidebar.activeIndex) {
	case 0:
		add(area.screenWidth);
		add(area.screenHeight);
		if (area.customValues.value) {
			add(area.screenX);
			add(area.screenY);
		}
		add(area.tabletWidth);
		add(area.tabletHeight);
		add(area.tabletX);
		add(area.tabletY);
		add(area.rotation);
		if (area.lockAspect.value)
			add(area.aspectRatio);
		break;
	case 1:
		if (filters.smoothingEnabled.value) {
			add(filters.smoothingLatency);
			add(filters.smoothingInterval);
		}
		if (filters.antichatterEnabled.value) {
			add(filters.antichatterStrength);
			add(filters.antichatterMultiplier);
		}
		if (filters.noiseEnabled.value) {
			add(filters.noiseBuffer);
			add(filters.noiseThreshold);
			add(filters.noiseIterations);
		}
		if (filters.reconstructorEnabled.value) {
			add(filters.reconStrength);
			add(filters.reconSmooth);
			add(filters.reconReverseEma);
		}
		if (filters.temporalEnabled.value) {
			add(filters.temporalPrediction);
			add(filters.temporalSmoothing);
			add(filters.temporalReverseEma);
			add(filters.temporalFollow);
		}
		if (filters.predictionEnabled.value) {
			add(filters.predictionStrength);
			add(filters.predictionSharpness);
		}
		if (filters.jitterStabEnabled.value) {
			add(filters.jitterStabRadius);
			add(filters.jitterStabRelease);
		}
		if (filters.lazyMouseEnabled.value) {
			add(filters.lazyMouseRadius);
			add(filters.lazyMouseSmooth);
		}
		if (filters.pressureCurveEnabled.value) {
			add(filters.pressureExponent);
			add(filters.pressureMin);
			add(filters.pressureMax);
		}
		if (aether.enabled.value) {
			if (aether.stabilizerEnabled.value) {
				add(aether.stabilizerStability);
				add(aether.stabilizerSensitivity);
			}
			if (aether.snappingEnabled.value) {
				add(aether.snappingInner);
				add(aether.snappingOuter);
			}
		}
		if (overclockEnabled.value)
			add(overclockHz);
		if (penRateLimitEnabled.value)
			add(penRateLimitHz);
		break;
	case 2:
		add(tipThreshold);
		add(dpiScale);
		break;
	default:
		break;
	}

	if (rows.empty())
		return false;

	int active = -1;
	for (int i = 0; i < (int)rows.size(); i++) {
		if (rows[i]->editMode) {
			active = i;
			break;
		}
	}
	if (active < 0)
		return false;

	bool changed = rows[active]->CommitEdit();
	int next = active + (reverse ? -1 : 1);
	if (next < 0) next = (int)rows.size() - 1;
	if (next >= (int)rows.size()) next = 0;
	rows[next]->BeginEdit();

	if (changed) {
		if (rows[active] == &dpiScale) {
			ApplyDpiScale();
			AutoSaveConfig();
		}
		else {
			if (sidebar.activeIndex == 0)
				ApplyAspectLock(rows[active] == &area.tabletHeight);
			ApplyAllSettings();
		}
	}
	return true;
}

void AetherApp::SwitchTabByKeyboard(int direction) {
	if (sidebar.tabs.empty())
		return;

	int oldTab = sidebar.activeIndex;
	int count = (int)sidebar.tabs.size();
	int next = (oldTab + direction) % count;
	if (next < 0) next += count;
	if (next == oldTab)
		return;

	prevTab = oldTab;
	sidebar.activeIndex = next;
	tabSpringT = 0.0f;
	tabSpringV = 0.0f;
	tabSlideOffset = (next > oldTab) ? 40.0f : -40.0f;
}

float AetherApp::GetSystemDpiScale() const {
	HWND target = hWnd ? hWnd : nullptr;
	HDC hdc = GetDC(target);
	float scale = 1.0f;
	if (hdc) {
		scale = GetDeviceCaps(hdc, LOGPIXELSX) / 96.0f;
		ReleaseDC(target, hdc);
	}
	return Clamp(scale, 0.75f, 2.50f);
}

float AetherApp::GetSelectedDpiScale() const {
	return Clamp(dpiScale.value / 100.0f, 0.75f, 2.00f);
}

void AetherApp::ApplyDpiScale() {
	if (!renderer.pDWriteFactory)
		return;

	// the slider already defaults to the system scale, so its value is the FINAL
	// scale - multiplying by the system DPI here applied it twice (1.25*1.25=1.5625)
	float uiScale = GetSelectedDpiScale();
	Theme::Runtime::SetUiScale(uiScale);
	renderer.SetDpiScale(uiScale);

	if (clientWidth > 0.5f && clientHeight > 0.5f) {
		Theme::Runtime::SetWindowSize(clientWidth / uiScale, clientHeight / uiScale);
		ClampScrollOffsets();
	}
}

void AetherApp::OnMouseMove(float x, float y) {

	float s = Theme::Runtime::UiScale;
	if (s > 0.001f) { x /= s; y /= s; }
	if (isPluginCatalogDragScrolling) {
		pluginCatalogScrollY = pluginCatalogDragStartOffset + (pluginCatalogDragStartY - y);
		ClampPluginCatalogScroll();
	}

	if (consoleSelecting && sidebar.activeIndex == 3) {
		int idx = ConsoleHitTest(x, y);
		if (idx >= 0) consoleSelEnd = idx;
	}

	if (isDragScrolling) {
		float dy = dragScrollStartY - y;
		float* scrollTarget = nullptr;
		switch (sidebar.activeIndex) {
		case 0: scrollTarget = &areaScrollY; break;
		case 1: scrollTarget = &filterScrollY; break;
		case 2: scrollTarget = &settingsScrollY; break;
		case 4: scrollTarget = &brushScrollY; break;
		}
		if (scrollTarget) {
			*scrollTarget = dragScrollStartOffset + dy;
			if (*scrollTarget < 0) *scrollTarget = 0;
			ClampScrollOffsets();
		}
	}
	if (x != mouseX || y != mouseY)
		lastActivityTime = std::chrono::steady_clock::now();
	mouseX = x; mouseY = y;
}
void AetherApp::OnMouseDown() {
	if (hWnd)
		SetFocus(hWnd);
	mouseDown = true;
	mouseClicked = true;
	lastActivityTime = std::chrono::steady_clock::now();
	if (sidebar.activeIndex == 3 && consoleLayoutCount > 0 &&
		mouseX >= consoleRectX && mouseX <= consoleRectX + consoleRectW &&
		mouseY >= consoleRectY && mouseY <= consoleRectY + consoleRectH) {
		int idx = ConsoleHitTest(mouseX, mouseY);
		if (idx >= 0) {
			consoleSelStart = idx;
			consoleSelEnd = idx;
			consoleSelecting = true;
		}
	}
	if (capturingButtonMap >= 0) {
		CycleSelector* btns[3] = { &buttonTip, &buttonBottom, &buttonTop };
		CycleSelector& btn = *btns[capturingButtonMap];
		btn.selected = 1;
		capturingButtonMap = -1;
		ApplyAllSettings();
		AutoSaveConfig();
		mouseDown = false;
		mouseClicked = false;
	}
}
void AetherApp::OnMouseUp() {
	mouseDown = false;
	isPluginCatalogDragScrolling = false;
	consoleSelecting = false;
	if (isDraggingArea) {
		isDraggingArea = false;
		dragTarget = 0;
		ApplyAllSettings();
	}
}

void AetherApp::OnMiddleMouseDown() {
	middleMouseDown = true;
	if (capturingButtonMap >= 0) {
		CycleSelector* btns[3] = { &buttonTip, &buttonBottom, &buttonTop };
		CycleSelector& btn = *btns[capturingButtonMap];
		btn.selected = 3;
		capturingButtonMap = -1;
		ApplyAllSettings();
		AutoSaveConfig();
		middleMouseDown = false;
	}

	if (mouseX > Theme::Size::SidebarWidth && mouseY > GetContentAreaTop() && mouseY < GetContentAreaBottom()) {
		isDragScrolling = true;
		dragScrollStartY = mouseY;
		switch (sidebar.activeIndex) {
		case 0: dragScrollStartOffset = areaScrollY; break;
		case 1: dragScrollStartOffset = filterScrollY; break;
		case 2: dragScrollStartOffset = settingsScrollY; break;
		case 4: dragScrollStartOffset = brushScrollY; break;
		default: dragScrollStartOffset = 0; break;
		}
	}
}

void AetherApp::OnMiddleMouseUp() {
	middleMouseDown = false;
	isDragScrolling = false;
}

void AetherApp::OnRightMouseDown() {
	rightMouseDown = true;
	if (capturingButtonMap >= 0) {
		CycleSelector* btns[3] = { &buttonTip, &buttonBottom, &buttonTop };
		CycleSelector& btn = *btns[capturingButtonMap];
		btn.selected = 2;
		capturingButtonMap = -1;
		ApplyAllSettings();
		AutoSaveConfig();
		rightMouseDown = false;
	}

	if (mouseX > Theme::Size::SidebarWidth && mouseY > GetContentAreaTop() && mouseY < GetContentAreaBottom()) {
		isDragScrolling = true;
		dragScrollStartY = mouseY;
		switch (sidebar.activeIndex) {
		case 0: dragScrollStartOffset = areaScrollY; break;
		case 1: dragScrollStartOffset = filterScrollY; break;
		case 2: dragScrollStartOffset = settingsScrollY; break;
		case 4: dragScrollStartOffset = brushScrollY; break;
		default: dragScrollStartOffset = 0; break;
		}
	}
}

void AetherApp::OnRightMouseUp() {
	rightMouseDown = false;
	isDragScrolling = false;
}
void AetherApp::OnXMouseDown(int xbutton) {
	if (capturingButtonMap >= 0) {
		CycleSelector* btns[3] = { &buttonTip, &buttonBottom, &buttonTop };
		CycleSelector& btn = *btns[capturingButtonMap];
		btn.selected = (xbutton == XBUTTON1) ? 4 : 5;
		capturingButtonMap = -1;
		ApplyAllSettings();
		AutoSaveConfig();
	}
}
void AetherApp::RefreshDetectedScreen() {
	int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
	int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
	int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
	int primaryWidth = GetSystemMetrics(SM_CXSCREEN);
	int primaryHeight = GetSystemMetrics(SM_CYSCREEN);

	virtualScreenX = (float)left;
	virtualScreenY = (float)top;
	primaryScreenW = (float)((primaryWidth > 0) ? primaryWidth : 1920);
	primaryScreenH = (float)((primaryHeight > 0) ? primaryHeight : 1080);
	detectedScreenW = (float)((width > 0) ? width : primaryScreenW);
	detectedScreenH = (float)((height > 0) ? height : primaryScreenH);

	displayTargets.clear();
	DisplayTarget desktop;
	desktop.x = 0;
	desktop.y = 0;
	desktop.width = detectedScreenW;
	desktop.height = detectedScreenH;
	desktop.label = L"Full desktop";
	displayTargets.push_back(desktop);

	MonitorEnumContext ctx;
	ctx.targets = &displayTargets;
	ctx.virtualLeft = left;
	ctx.virtualTop = top;
	EnumDisplayMonitors(nullptr, nullptr, EnumDisplayTargetProc, reinterpret_cast<LPARAM>(&ctx));

	if (selectedDisplayTarget >= (int)displayTargets.size())
		selectedDisplayTarget = 0;
}

void AetherApp::SendDisplaySettingsToDriver() {
	if (!driver.isConnected)
		return;

	char cmd[256];
	sprintf_s(cmd, "DesktopSize %.0f %.0f", detectedScreenW, detectedScreenH);
	driver.SendCommand(cmd);
	SendStaticMonitorInfoToDriver();

	float actualScreenX = area.screenX.value + virtualScreenX;
	float actualScreenY = area.screenY.value + virtualScreenY;
	sprintf_s(cmd, "ScreenArea %.0f %.0f %.0f %.0f",
		area.screenWidth.value, area.screenHeight.value,
		actualScreenX, actualScreenY);
	driver.SendCommand(cmd);
	driver.SendCommand("UpdateMonitorInfo");
}

void AetherApp::SendStaticMonitorInfoToDriver() {
	if (!driver.isConnected)
		return;

	char cmd[256];
	sprintf_s(cmd, "StaticMonitorInfo %.0f %.0f %.0f %.0f %.0f %.0f",
		primaryScreenW,
		primaryScreenH,
		detectedScreenW,
		detectedScreenH,
		virtualScreenX,
		virtualScreenY);
	driver.SendCommand(cmd);
}

void AetherApp::SendStartupSettingsToDriver() {
	if (!driver.isConnected)
		return;

	char cmd[256];
	sprintf_s(cmd, "DesktopSize %.0f %.0f", detectedScreenW, detectedScreenH);
	driver.SendCommand(cmd);
	SendStaticMonitorInfoToDriver();

	float actualScreenX = area.screenX.value + virtualScreenX;
	float actualScreenY = area.screenY.value + virtualScreenY;
	sprintf_s(cmd, "ScreenArea %.0f %.0f %.0f %.0f",
		area.screenWidth.value, area.screenHeight.value,
		actualScreenX, actualScreenY);
	driver.SendCommand(cmd);
	// unknown tablet dims (fresh connect): the 95mm fallback clamp would corrupt
	// a Center Y saved for a larger tablet - skip until real dims arrive
	{
		DriverBridge::TabletInfo ti = driver.GetTabletInfo();
		if (ti.width > 1.0f && ti.height > 1.0f)
			ClampTabletAreaToFull(ti.width, ti.height);
	}
	sprintf_s(cmd, "TabletArea %.2f %.2f %.2f %.2f",
		area.tabletWidth.value, area.tabletHeight.value,
		area.tabletX.value, area.tabletY.value);
	driver.SendCommand(cmd);

	sprintf_s(cmd, "Rotate %.1f", area.rotation.value);
	driver.SendCommand(cmd);

	const char* modes[] = { "Mode Absolute", "Mode Relative", "Mode Digitizer", "Mode RawAbsolute" };
	driver.SendCommand(modes[outputMode.selected]);

	sprintf_s(cmd, "Sensitivity %.4f", area.screenWidth.value / area.tabletWidth.value);
	driver.SendCommand(cmd);

	driver.SendCommand("UpdateMonitorInfo");

	sprintf_s(cmd, "ButtonMap %d %d %d",
		buttonTip.selected, buttonBottom.selected, buttonTop.selected);
	driver.SendCommand(cmd);

	driver.SendCommand(areaClipping.value ? "AreaClipping on" : "AreaClipping off");
	driver.SendCommand(areaLimiting.value ? "AreaLimiting on" : "AreaLimiting off");
	sprintf_s(cmd, "TipThreshold %.0f", tipThreshold.value);
	driver.SendCommand(cmd);
	sprintf_s(cmd, "Overclock %s %.0f", overclockEnabled.value ? "on" : "off", overclockHz.value);
	driver.SendCommand(cmd);
	sprintf_s(cmd, "PenRateLimit %s %.0f", penRateLimitEnabled.value ? "on" : "off", penRateLimitHz.value);
	driver.SendCommand(cmd);

	SendFilterSettings();
	driver.SendCommand("PluginReload");
	Sleep(80);
	SendPluginSettings();

	SendActionHotkeysToDriver();

	driver.SendCommand("start");
}


static bool IsWindowsAutoStartEnabled() {
    const wchar_t* keyName = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
    HKEY hKey;
    if (RegOpenKeyW(HKEY_CURRENT_USER, keyName, &hKey) != ERROR_SUCCESS) return false;
    wchar_t buf[1];
    DWORD type, size = sizeof(buf);
    bool exists = (RegQueryValueExW(hKey, L"AetherGUI", NULL, &type, NULL, &size) == ERROR_SUCCESS);
    RegCloseKey(hKey);
    return exists;
}

static void SetWindowsAutoStart(bool enable) {
    const wchar_t* keyName = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(NULL, exePath, MAX_PATH);
    HKEY hKey;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, keyName, 0, NULL, 0, KEY_SET_VALUE, NULL, &hKey, NULL) != ERROR_SUCCESS) return;
    if (enable) {
        wchar_t cmd[MAX_PATH + 64];
        swprintf_s(cmd, MAX_PATH + 64, L"\"%s\" --minimized", exePath);
        DWORD len = (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t));
        RegSetValueExW(hKey, L"AetherGUI", 0, REG_SZ, (const BYTE*)cmd, len);
    } else {
        RegDeleteValueW(hKey, L"AetherGUI");
    }
    RegCloseKey(hKey);
}

bool AetherApp::isAutoStartEnabled() const {
	return autoStartEnabled;
}

void AetherApp::toggleAutoStart() {
	autoStartEnabled = !autoStartEnabled;
	SetWindowsAutoStart(autoStartEnabled);
}


bool AetherApp::StartDriverService() {
	if (driver.isConnected)
		return true;

	int cb = WideCharToMultiByte(CP_UTF8, 0, servicePath.c_str(), -1, nullptr, 0, nullptr, nullptr);
	std::string utf8(cb > 0 ? cb - 1 : 0, '\0');
	if (cb > 0)
		WideCharToMultiByte(CP_UTF8, 0, servicePath.c_str(), -1, utf8.data(), cb, nullptr, nullptr);
	driver.DebugLog("APP", "StartDriverService(): launching '%s' (retry %d)",
		utf8.c_str(), autoStartRetryCount);

	if (!driver.Start(servicePath)) {
		driver.DebugLog("APP", "StartDriverService(): driver.Start returned false");
		return false;
	}

	pendingStartupSettingsTimer = 0.8f;

	pendingTabletInfoResync = true;
	lastSeenTabletWidth = -1.0f;
	lastSeenTabletHeight = -1.0f;
	return true;
}

void AetherApp::ApplyDisplayTarget(int index) {
	if (displayTargets.empty())
		return;

	if (index < 0)
		index = (int)displayTargets.size() - 1;
	if (index >= (int)displayTargets.size())
		index = 0;

	selectedDisplayTarget = index;
	const DisplayTarget& target = displayTargets[selectedDisplayTarget];
	area.screenWidth.value = target.width;
	area.screenHeight.value = target.height;
	area.screenX.value = target.x;
	area.screenY.value = target.y;
	if (!area.lockAspect.value && target.height > 1.0f) {
		area.aspectRatio.value = Clamp(target.width / target.height, area.aspectRatio.minVal, area.aspectRatio.maxVal);
		area.aspectRatio.animValue = area.aspectRatio.value;
	}

	ClampScreenArea();
	ApplyAspectLock(false);
	SendStartupSettingsToDriver();
}

float AetherApp::GetScreenAspectRatio() const {
	if (area.lockAspect.value)
		return Clamp(area.aspectRatio.value, 0.50f, 3.00f);

	float screenW = area.screenWidth.value;
	float screenH = area.screenHeight.value;

	if (screenW <= 1.0f) screenW = (detectedScreenW > 1.0f) ? detectedScreenW : 1920.0f;
	if (screenH <= 1.0f) screenH = (detectedScreenH > 1.0f) ? detectedScreenH : 1080.0f;

	return Clamp(screenW / screenH, 0.1f, 10.0f);
}

void AetherApp::ClampScreenArea() {
	float desktopW = std::max(100.0f, detectedScreenW);
	float desktopH = std::max(100.0f, detectedScreenH);
	float targetX = 0.0f;
	float targetY = 0.0f;
	float targetW = desktopW;
	float targetH = desktopH;

	if (selectedDisplayTarget >= 0 && selectedDisplayTarget < (int)displayTargets.size()) {
		const DisplayTarget& target = displayTargets[selectedDisplayTarget];
		targetX = target.x;
		targetY = target.y;
		targetW = std::max(100.0f, target.width);
		targetH = std::max(100.0f, target.height);
	}

	area.screenWidth.maxVal = targetW;
	area.screenHeight.maxVal = targetH;

	area.screenWidth.value = Clamp(area.screenWidth.value, area.screenWidth.minVal, targetW);
	area.screenHeight.value = Clamp(area.screenHeight.value, area.screenHeight.minVal, targetH);

	if (unlockAreaBounds.value) {
		// free move: allow one desktop beyond each edge
		area.screenX.minVal = targetX - targetW;
		area.screenY.minVal = targetY - targetH;
		area.screenX.maxVal = targetX + targetW;
		area.screenY.maxVal = targetY + targetH;
	} else {
		float maxX = targetX + targetW - area.screenWidth.value;
		float maxY = targetY + targetH - area.screenHeight.value;
		if (maxX < targetX) maxX = targetX;
		if (maxY < targetY) maxY = targetY;
		area.screenX.minVal = targetX;
		area.screenY.minVal = targetY;
		area.screenX.maxVal = maxX;
		area.screenY.maxVal = maxY;
	}

	area.screenX.value = Clamp(area.screenX.value, area.screenX.minVal, area.screenX.maxVal);
	area.screenY.value = Clamp(area.screenY.value, area.screenY.minVal, area.screenY.maxVal);
}

void AetherApp::CenterScreenArea() {
	float targetX = 0.0f;
	float targetY = 0.0f;
	float targetW = detectedScreenW;
	float targetH = detectedScreenH;
	if (selectedDisplayTarget >= 0 && selectedDisplayTarget < (int)displayTargets.size()) {
		const DisplayTarget& target = displayTargets[selectedDisplayTarget];
		targetX = target.x;
		targetY = target.y;
		targetW = target.width;
		targetH = target.height;
	}

	float offsetX = std::max(0.0f, targetW - area.screenWidth.value) * 0.5f;
	float offsetY = std::max(0.0f, targetH - area.screenHeight.value) * 0.5f;
	area.screenX.value = targetX + offsetX;
	area.screenY.value = targetY + offsetY;
	ClampScreenArea();
}

void AetherApp::ClampTabletAreaToFull(float fullTabletW, float fullTabletH) {
	if (area.tabletX.value <= 0.01f) area.tabletX.value = fullTabletW * 0.5f;
	if (area.tabletY.value <= 0.01f) area.tabletY.value = fullTabletH * 0.5f;
	area.tabletWidth.value = Clamp(area.tabletWidth.value, area.tabletWidth.minVal, fullTabletW);
	area.tabletHeight.value = Clamp(area.tabletHeight.value, area.tabletHeight.minVal, fullTabletH);

	if (!unlockAreaBounds.value) {
		float halfW = area.tabletWidth.value * 0.5f;
		float halfH = area.tabletHeight.value * 0.5f;
		area.tabletX.value = Clamp(area.tabletX.value, halfW, fullTabletW - halfW);
		area.tabletY.value = Clamp(area.tabletY.value, halfH, fullTabletH - halfH);
	} else {
		// free move: the center may sit outside the tablet surface
		area.tabletX.minVal = -fullTabletW;
		area.tabletX.maxVal = fullTabletW * 2.0f;
		area.tabletY.minVal = -fullTabletH;
		area.tabletY.maxVal = fullTabletH * 2.0f;
		area.tabletX.value = Clamp(area.tabletX.value, area.tabletX.minVal, area.tabletX.maxVal);
		area.tabletY.value = Clamp(area.tabletY.value, area.tabletY.minVal, area.tabletY.maxVal);
	}
}

void AetherApp::ApplyAspectLock(bool preserveHeight) {
	DriverBridge::TabletInfo ti = driver.GetTabletInfo();
	if (ti.width <= 1.0f || ti.height <= 1.0f) return;
	float fullTabletW = ti.width;
	float fullTabletH = ti.height;

	if (area.lockAspect.value) {
		float aspect = GetScreenAspectRatio();

		if (preserveHeight) {
			area.tabletWidth.value = area.tabletHeight.value * aspect;
			if (area.tabletWidth.value > fullTabletW) {
				area.tabletWidth.value = fullTabletW;
				area.tabletHeight.value = area.tabletWidth.value / aspect;
			}
		}
		else {
			area.tabletHeight.value = area.tabletWidth.value / aspect;
			if (area.tabletHeight.value > fullTabletH) {
				area.tabletHeight.value = fullTabletH;
				area.tabletWidth.value = area.tabletHeight.value * aspect;
			}
		}
	}

	ClampTabletAreaToFull(fullTabletW, fullTabletH);
}

void AetherApp::OnResize(UINT width, UINT height) {
	if (width == 0 || height == 0)
		return;

	clientWidth = (float)width;
	clientHeight = (float)height;

	ApplyDpiScale();
	float s = Theme::Runtime::UiScale;
	if (s < 0.001f) s = 1.0f;
	Theme::Runtime::SetWindowSize(clientWidth / s, clientHeight / s);
	renderer.Resize(width, height);
	ClampScrollOffsets();
}

void AetherApp::OnDisplayChange() {
	RefreshDetectedScreen();
	ClampScreenArea();
	if (!area.lockAspect.value && area.screenHeight.value > 1.0f) {
		area.aspectRatio.value = Clamp(area.screenWidth.value / area.screenHeight.value, area.aspectRatio.minVal, area.aspectRatio.maxVal);
		area.aspectRatio.animValue = area.aspectRatio.value;
	}
	ApplyAspectLock(false);
	SendDisplaySettingsToDriver();
	AutoSaveConfig();
}

void AetherApp::OnMouseWheel(float delta) {
	lastActivityTime = std::chrono::steady_clock::now();
	scrollDelta += delta;
	float scrollSpeed = 40.0f;
	if (pluginManagerOpen && !pluginSourceEditorOpen) {
		float overlayW = Theme::Runtime::WindowWidth;
		float overlayH = Theme::Runtime::WindowHeight;
		float w = std::min(960.0f, overlayW - 36.0f);
		float h = std::min(650.0f, overlayH - 54.0f);
		float x = (overlayW - w) * 0.5f;
		float y = (overlayH - h) * 0.5f;
		if (PointInRect(mouseX, mouseY, x + 14.0f, y + 88.0f, w - 28.0f, h - 148.0f)) {
			pluginCatalogScrollY -= delta * scrollSpeed;
			ClampPluginCatalogScroll();
			return;
		}
	}
	switch (sidebar.activeIndex) {
	case 0: areaScrollY -= delta * scrollSpeed; break;
	case 1: filterScrollY -= delta * scrollSpeed; break;
	case 2: settingsScrollY -= delta * scrollSpeed; break;
	case 3: consoleScrollY += delta * scrollSpeed; break;
	case 4: doctorScrollY -= delta * scrollSpeed; break;
	case 5: brushScrollY -= delta * scrollSpeed; break;
	}
	if (areaScrollY < 0) areaScrollY = 0;
	if (filterScrollY < 0) filterScrollY = 0;
	ClampScrollOffsets();
}

void AetherApp::OnChar(wchar_t ch) {
	if (bgUrlModalOpen) {
		bgUrlInput.OnChar(ch);
		return;
	}
if (pluginSourceEditorOpen) {
		pluginRepoOwnerInput.OnChar(ch);
		pluginRepoNameInput.OnChar(ch);
		pluginRepoRefInput.OnChar(ch);
		return;
	}

	bool tabletWidthCommitted = area.tabletWidth.OnChar(ch);
	bool tabletHeightCommitted = area.tabletHeight.OnChar(ch);
	bool tabletXCommitted = area.tabletX.OnChar(ch);
	bool tabletYCommitted = area.tabletY.OnChar(ch);
	bool screenWidthCommitted = area.screenWidth.OnChar(ch);
	bool screenHeightCommitted = area.screenHeight.OnChar(ch);
	bool screenXCommitted = area.screenX.OnChar(ch);
	bool screenYCommitted = area.screenY.OnChar(ch);
	bool rotationCommitted = area.rotation.OnChar(ch);
	bool aspectCommitted = area.aspectRatio.OnChar(ch);
	bool dpiCommitted = dpiScale.OnChar(ch);
	bool settingsCommitted = tipThreshold.OnChar(ch);
	bool filterCommitted = overclockHz.OnChar(ch);
	bool appearanceCommitted = bgImageOpacity.OnChar(ch);
	filterCommitted |= penRateLimitHz.OnChar(ch);

	filterCommitted |= filters.smoothingLatency.OnChar(ch); filterCommitted |= filters.smoothingInterval.OnChar(ch);
	filterCommitted |= filters.antichatterStrength.OnChar(ch); filterCommitted |= filters.antichatterMultiplier.OnChar(ch);
	filterCommitted |= filters.noiseBuffer.OnChar(ch); filterCommitted |= filters.noiseThreshold.OnChar(ch); filterCommitted |= filters.noiseIterations.OnChar(ch);
	filterCommitted |= filters.reconStrength.OnChar(ch); filterCommitted |= filters.reconSmooth.OnChar(ch); filterCommitted |= filters.reconReverseEma.OnChar(ch);
	filterCommitted |= filters.predictionStrength.OnChar(ch); filterCommitted |= filters.predictionSharpness.OnChar(ch);
	filterCommitted |= filters.jitterStabRadius.OnChar(ch); filterCommitted |= filters.jitterStabRelease.OnChar(ch);
	filterCommitted |= filters.lazyMouseRadius.OnChar(ch); filterCommitted |= filters.lazyMouseSmooth.OnChar(ch);
	filterCommitted |= filters.temporalPrediction.OnChar(ch); filterCommitted |= filters.temporalSmoothing.OnChar(ch); filterCommitted |= filters.temporalReverseEma.OnChar(ch); filterCommitted |= filters.temporalFollow.OnChar(ch); filterCommitted |= filters.pressureExponent.OnChar(ch); filterCommitted |= filters.pressureMin.OnChar(ch); filterCommitted |= filters.pressureMax.OnChar(ch);
	filterCommitted |= aether.stabilizerStability.OnChar(ch); filterCommitted |= aether.stabilizerSensitivity.OnChar(ch);
	for (size_t pluginIndex = 0; pluginIndex < pluginEntries.size(); ++pluginIndex) {
		// only enabled plugins draw their sliders - do not type into hidden edit boxes
		if (!pluginEntries[pluginIndex].enabled.value) continue;
		for (auto& option : pluginEntries[pluginIndex].options) {
			if (option.kind == PluginEntry::PluginOption::SliderOption && option.slider.OnChar(ch)) {
				SendPluginOption(pluginIndex, option);
				filterCommitted = true;
			}
		}
	}

	if (appearanceCommitted) AutoSaveConfig();

	bool areaCommitted =
		tabletWidthCommitted || tabletHeightCommitted || tabletXCommitted || tabletYCommitted ||
		screenWidthCommitted || screenHeightCommitted || screenXCommitted || screenYCommitted ||
		rotationCommitted || aspectCommitted;

	if (screenWidthCommitted || screenHeightCommitted) {
		if (area.autoCenter.value) {
			CenterScreenArea();
		}
		else if (area.customValues.value) {
			ClampScreenArea();
		}
		else {
			CenterScreenArea();
		}
		if (!area.lockAspect.value && area.screenHeight.value > 1.0f) {
			area.aspectRatio.value = Clamp(area.screenWidth.value / area.screenHeight.value, area.aspectRatio.minVal, area.aspectRatio.maxVal);
			area.aspectRatio.animValue = area.aspectRatio.value;
		}
	}

	if (areaCommitted) {
		if (tabletWidthCommitted || tabletHeightCommitted || aspectCommitted || area.lockAspect.value)
			ApplyAspectLock(tabletHeightCommitted && !tabletWidthCommitted);
		ApplyAllSettings();
	}
	else if (dpiCommitted) {
		ApplyDpiScale();
		AutoSaveConfig();
	}
	else if (settingsCommitted || filterCommitted) {
		ApplyAllSettings();
	}

	if (slotHexInput.OnChar(ch)) {
		if (editingTheme >= 0 && editingTheme < uiThemeCount && editingSlot >= 0) {
			std::wstring hex = slotHexInput.GetText();
			const wchar_t* p = hex.c_str();
			if (p[0] == L'#') p++;
			if (wcslen(p) >= 6) {
				int ri = 0, gi = 0, bi = 0;
				swscanf_s(p, L"%02x%02x%02x", &ri, &gi, &bi);
				float r = ri / 255.0f, g = gi / 255.0f, b = bi / 255.0f;
				SetThemeSlotColor(uiThemes[editingTheme], editingSlot, r, g, b);
				themeEdited[editingTheme] = true;
				slotPicker.SetRGB(r, g, b);
				if (editingTheme == currentTheme) {
					Theme::ApplyTheme(uiThemes[editingTheme]);
					if (hWnd) { extern void ApplyAetherWindowTheme(HWND); ApplyAetherWindowTheme(hWnd); }
				}
				AutoSaveConfig();
			}
		}
	}

	if (hexColorInput.OnChar(ch)) {
		std::wstring hex = hexColorInput.GetText();
		const wchar_t* p = hex.c_str();
		if (p[0] == L'#') p++;
		if (wcslen(p) >= 6) {
			int ri = 0, gi = 0, bi = 0;
			swscanf_s(p, L"%02x%02x%02x", &ri, &gi, &bi);
			Theme::Custom::SetAccent(ri / 255.0f, gi / 255.0f, bi / 255.0f);
			accentPicker.SetRGB(ri / 255.0f, gi / 255.0f, bi / 255.0f);
			AutoSaveConfig();
		}
	}

	if (consoleInput.OnChar(ch)) {
		std::wstring wcmd = consoleInput.GetText();
		if (wcmd.length() > 0) {
			std::string cmd = WideToUtf8(wcmd);
			driver.SendCommand(cmd);
			commandHistory.push_back(cmd);
			commandHistoryIdx = (int)commandHistory.size();
			consoleInput.Clear();
		}
	}
}

void AetherApp::OnKeyDown(int vk) {
	if ((GetKeyState(VK_CONTROL) & 0x8000) && vk == 'C' && sidebar.activeIndex == 3 && consoleSelStart >= 0) {
		CopyConsoleSelectionToClipboard();
		return;
	}
	bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
	bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

	
	if (capturingButtonMap >= 0 && capturingButtonMap < 3) {
		CycleSelector* btns[3] = { &buttonTip, &buttonBottom, &buttonTop };
		CycleSelector& btn = *btns[capturingButtonMap];
		if (vk == VK_ESCAPE) {
			btn.selected = 0; 
			capturingButtonMap = -1;
			ApplyAllSettings();
			AutoSaveConfig();
			return;
		}
		if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
			vk == VK_SHIFT   || vk == VK_LSHIFT   || vk == VK_RSHIFT   ||
			vk == VK_MENU    || vk == VK_LMENU    || vk == VK_RMENU    ||
			vk == VK_LWIN    || vk == VK_RWIN) {
			return; 
		}
		
		if (vk >= 0x41 && vk <= 0x5A) { 
			wchar_t label[8]; swprintf_s(label, L"Key %c", (wchar_t)vk);
			int found = -1;
			for (int j = 0; j < btn.optionCount; ++j) {
				if (wcscmp(btn.options[j], label) == 0) { found = j; break; }
			}
			if (found < 0 && btn.optionCount < 16) { btn.options[btn.optionCount++] = label; found = btn.optionCount - 1; }
			if (found >= 0) btn.selected = found;
		}
		capturingButtonMap = -1;
		ApplyAllSettings();
		AutoSaveConfig();
		return;
	}

	if (capturingHotkeySlot >= 0 && capturingHotkeySlot < kConfigHotkeyCount) {
		if (vk == VK_ESCAPE) { capturingHotkeySlot = -1; return; }

		if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
			vk == VK_SHIFT   || vk == VK_LSHIFT   || vk == VK_RSHIFT   ||
			vk == VK_MENU    || vk == VK_LMENU    || vk == VK_RMENU    ||
			vk == VK_LWIN    || vk == VK_RWIN) {
			return;
		}
		bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
		bool win = (GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000);
		UINT mods = 0;
		if (ctrl)  mods |= MOD_CONTROL;
		if (shift) mods |= MOD_SHIFT;
		if (alt)   mods |= MOD_ALT;
		if (win)   mods |= MOD_WIN;
		configHotkeys[capturingHotkeySlot].mods = mods;
		configHotkeys[capturingHotkeySlot].vk   = (UINT)vk;
		capturingHotkeySlot = -1;
		RegisterConfigHotkeys();
		AutoSaveConfig();
		return;
	}

	if (capturingActionHotkey >= 0 && capturingActionHotkey < kActionHotkeyCount) {
		if (vk == VK_ESCAPE) {
			actionHotkeys[capturingActionHotkey].vk = 0;
			actionHotkeys[capturingActionHotkey].mods = 0;
			capturingActionHotkey = -1;
			SendActionHotkeysToDriver();
			AutoSaveConfig();
			return;
		}
		if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
			vk == VK_SHIFT   || vk == VK_LSHIFT   || vk == VK_RSHIFT   ||
			vk == VK_MENU    || vk == VK_LMENU    || vk == VK_RMENU    ||
			vk == VK_LWIN    || vk == VK_RWIN) {
			return;
		}
		bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
		bool win = (GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000);
		UINT mods = 0;
		if (ctrl)  mods |= MOD_CONTROL;
		if (shift) mods |= MOD_SHIFT;
		if (alt)   mods |= MOD_ALT;
		if (win)   mods |= MOD_WIN;
		actionHotkeys[capturingActionHotkey].mods = mods;
		actionHotkeys[capturingActionHotkey].vk   = (UINT)vk;
		if (actionHotkeys[capturingActionHotkey].actionIndex <= 0)
			actionHotkeys[capturingActionHotkey].actionIndex = 1;
		capturingActionHotkey = -1;
		SendActionHotkeysToDriver();
		AutoSaveConfig();
		return;
	}

	if (bgUrlModalOpen) {
		if (vk == VK_ESCAPE) {
			bgUrlModalOpen = false;
			return;
		}
		if (vk == VK_RETURN && !bgUrlBusy.load()) {
			std::wstring url = bgUrlInput.buffer;
			if (!url.empty())
				StartBgUrlDownload(url);
			return;
		}
		if (bgUrlInput.OnKeyDown(vk)) return;
	}
if (pluginSourceEditorOpen) {
		if (vk == VK_ESCAPE) {
			pluginSourceEditorOpen = false;
			return;
		}
		if (pluginRepoOwnerInput.OnKeyDown(vk)) return;
		if (pluginRepoNameInput.OnKeyDown(vk)) return;
		if (pluginRepoRefInput.OnKeyDown(vk)) return;
	}
	if (updateModalOpen && vk == VK_ESCAPE) {
		updateModalOpen = false;
		return;
	}
	if (runtimeMissingModalOpen && vk == VK_ESCAPE) {
		runtimeMissingModalOpen = false;
		return;
	}
	if (vmultiMissingModalOpen && vk == VK_ESCAPE) {
		vmultiMissingModalOpen = false;
		return;
	}
	if (calibrationOpen && vk == VK_ESCAPE) {
		calibrationOpen = false;
		return;
	}
	if (pluginManagerOpen && vk == VK_ESCAPE) {
		pluginManagerOpen = false;
		return;
	}
	if (ctrl && vk == 'Z' && !slotHexInput.focused && !hexColorInput.focused && !consoleInput.focused) {
		UndoLastSettingsChange();
		return;
	}
	if (vk == VK_TAB) {
		if (FocusNextEditableRow(shift))
			return;
		if (!IsTextEditingActive())
			SwitchTabByKeyboard(shift ? -1 : 1);
		return;
	}

	Slider* editableSliders[] = {
		&area.tabletWidth, &area.tabletHeight, &area.tabletX, &area.tabletY,
		&area.screenWidth, &area.screenHeight, &area.screenX, &area.screenY,
		&area.rotation, &area.aspectRatio, &dpiScale, &tipThreshold, &overclockHz, &penRateLimitHz,
		&filters.smoothingLatency, &filters.smoothingInterval,
		&filters.noiseBuffer, &filters.noiseThreshold, &filters.noiseIterations,
		&filters.reconStrength, &filters.reconSmooth, &filters.reconReverseEma,
		&filters.predictionStrength, &filters.predictionSharpness,
		&filters.lazyMouseRadius, &filters.lazyMouseSmooth, &filters.pressureExponent, &filters.pressureMin, &filters.pressureMax,
		&aether.stabilizerStability, &aether.stabilizerSensitivity
	};
	for (Slider* slider : editableSliders) {
		if (slider->OnKeyDown(vk, ctrl, shift)) return;
	}
	for (auto& plugin : pluginEntries) {
		for (auto& option : plugin.options) {
			if (option.kind == PluginEntry::PluginOption::SliderOption && option.slider.OnKeyDown(vk, ctrl, shift)) return;
		}
	}

	if (slotHexInput.OnKeyDown(vk)) return;
	if (hexColorInput.OnKeyDown(vk)) return;
	if (consoleInput.OnKeyDown(vk)) return;

	if (consoleInput.focused && !commandHistory.empty()) {
		if (vk == VK_UP) {
			commandHistoryIdx--;
			if (commandHistoryIdx < 0) commandHistoryIdx = 0;
			std::wstring wcmd(commandHistory[commandHistoryIdx].begin(), commandHistory[commandHistoryIdx].end());
			wcscpy_s(consoleInput.buffer, wcmd.c_str());
			consoleInput.cursor = (int)wcmd.length();
		}
		if (vk == VK_DOWN) {
			commandHistoryIdx++;
			if (commandHistoryIdx >= (int)commandHistory.size()) {
				commandHistoryIdx = (int)commandHistory.size();
				consoleInput.Clear();
			} else {
				std::wstring wcmd(commandHistory[commandHistoryIdx].begin(), commandHistory[commandHistoryIdx].end());
				wcscpy_s(consoleInput.buffer, wcmd.c_str());
				consoleInput.cursor = (int)wcmd.length();
			}
		}
	}
}

float AetherApp::GetContentAreaTop() {
	return Theme::Size::HeaderHeight;
}

float AetherApp::GetContentAreaBottom() {
	return Theme::Runtime::WindowHeight - 28;
}

void AetherApp::BeginClipContent() {
	if (!renderer.pRT) return;
	D2D1_RECT_F clip = D2D1::RectF(
		Theme::Size::SidebarWidth, GetContentAreaTop(),
		Theme::Runtime::WindowWidth, GetContentAreaBottom()
	);
	renderer.pRT->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
}

void AetherApp::EndClipContent() {
	if (!renderer.pRT) return;
	renderer.pRT->PopAxisAlignedClip();
}

void AetherApp::Tick() {
	auto now = std::chrono::high_resolution_clock::now();
	deltaTime = std::chrono::duration<float>(now - lastFrameTime).count();
	if (deltaTime > 0.1f) deltaTime = 0.016f;
	lastFrameTime = now;

	PollForegroundProcess();
	TickCalibration();

	driver.PollShmem();

	if (bgUrlDone.load()) {
		bgUrlBusy = false;
		bgUrlDone = false;
		if (!bgUrlResultPath.empty()) {
			if (bgImageBitmap) { bgImageBitmap->Release(); bgImageBitmap = nullptr; }
			// drop the RAM copy and the disk cache or the loader shows the previous image
			bgLastPixels.clear(); bgLastPixels.shrink_to_fit(); bgLastW = bgLastH = 0;
			DeleteFileW(GetBgCachePath().c_str());
			bgImagePath = bgUrlResultPath;
			bgImageUrl = bgUrlLastUrl;
			bgImageLoaded = false;
			bgImageFailed = false;
			bgUrlStatus.clear();
			bgUrlModalOpen = false;
			AutoSaveConfig();
		} else {
			bgUrlStatus = bgUrlResultError;
			bgUrlStatusIsError = true;
		}
	}

	// a Preset hotkey was relayed by the service - load the matching config file
	if (int presetN = driver.pendingPreset.exchange(0)) {
		if (!ConfigHasPreset(presetN))
			MigrateLegacyPreset(presetN);
		if (LoadPresetFromConfig(presetN))
			AutoSaveConfig();
		else
			driver.DebugLog("CFG", "Preset %d requested but not saved", presetN);
	}

	Tooltip::Reset();

	// a bitmap from the old D2D device dies with it (minimize/restore, display change) - reload from the local cache;
	// also re-decode when the window grew well past the decoded resolution
	// decode at native resolution (capped at 4K long side): cover-fit then only
	// downscales, so a wide 3360x1440 image stays pixel-sharp instead of being
	// upscaled back after a window-sized decode
	UINT bgWantMax = 4096;
	if (bgImageBitmap && renderer.deviceGeneration != bgBitmapGen) {
		bgImageBitmap->Release(); bgImageBitmap = nullptr;
		// re-wrap synchronously from the RAM copy: alt-tab back must not show
		// a frame without the background while the worker re-reads the cache
		if (bgIsGif && !bgGifFramesBuf.empty()) {
			for (ID2D1Bitmap* b : bgGifBitmaps) if (b) b->Release();
			bgGifBitmaps.clear();
			bgGifDelays.clear();
			bool allOk = true;
			for (auto& gf : bgGifFramesBuf) {
				HRESULT hr2 = S_OK;
				ID2D1Bitmap* bmp2 = renderer.CreateBitmapFromPixels(gf.px.data(), gf.w, gf.h, &hr2);
				if (bmp2) { bgGifBitmaps.push_back(bmp2); bgGifDelays.push_back(gf.delayMs); }
				else { allOk = false; break; }
			}
			if (!allOk) bgImageLoaded = false;
			else { bgGifFrame = 0; bgBitmapGen = renderer.deviceGeneration; }
		}
		else if (bgLastW && bgLastH && bgLastPixels.size() >= (size_t)bgLastW * bgLastH * 4) {
			HRESULT rewrapHr = S_OK;
			ID2D1Bitmap* bmp = renderer.CreateBitmapFromPixels(bgLastPixels.data(), bgLastW, bgLastH, &rewrapHr);
			if (bmp) {
				bgImageBitmap = bmp;
				bgBitmapGen = renderer.deviceGeneration;
			}
			else {
				bgImageLoaded = false;
			}
		}
		else {
			bgImageLoaded = false;
		}
	}
	if (bgImageBitmap && bgWantMax > bgDecodeMax + 256) {
		// window grew: keep showing the current bitmap while the worker re-decodes
		bgImageLoaded = false;
	}
	if (!bgImagePath.empty() && !bgImageLoaded && !perfMode) {
		// the disk read happens on a worker thread: a OneDrive path can stall on the network for minutes,
		// and a stall inside Tick would freeze the window white
		if (bgReadThread.joinable() && bgReadDone.load()) {
			bgReadThread.join();
			driver.DebugLog("BGIMG", "worker done ok=%d %ux%u", bgReadOk ? 1 : 0, bgPixelW, bgPixelH);
			bgReadDone.store(false);
			bgImageLoaded = true;
			HRESULT imgHr = S_OK;
			if (bgIsGif && !bgGifFramesBuf.empty()) {
				for (ID2D1Bitmap* b : bgGifBitmaps) if (b) b->Release();
				bgGifBitmaps.clear();
				bgGifDelays.clear();
				bool allOk = true;
				for (auto& gf : bgGifFramesBuf) {
					HRESULT hr2 = S_OK;
					ID2D1Bitmap* bmp2 = renderer.CreateBitmapFromPixels(gf.px.data(), gf.w, gf.h, &hr2);
					if (bmp2) { bgGifBitmaps.push_back(bmp2); bgGifDelays.push_back(gf.delayMs); }
					else { allOk = false; break; }
				}
				if (allOk && !bgGifBitmaps.empty()) {
					bgGifFrame = 0; bgGifElapsed = 0.0;
					if (bgImageBitmap) { bgImageBitmap->Release(); bgImageBitmap = nullptr; }
					bgImageFailed = false; bgImageErrorText[0] = 0;
					bgBitmapGen = renderer.deviceGeneration; bgDecodeMax = bgWantMax;
					bgLastPixels.clear(); bgLastW = bgLastH = 0;
					bgPixels.clear(); bgPixelW = bgPixelH = 0;
				} else {
					bgImageFailed = true;
					swprintf_s(bgImageErrorText, L"GIF load failed");
				}
			}
			else if (bgReadOk && bgPixelW && bgPixelH) {
				ID2D1Bitmap* bmp = renderer.CreateBitmapFromPixels(bgPixels.data(), bgPixelW, bgPixelH, &imgHr);
				if (bmp) {
					if (bgImageBitmap) bgImageBitmap->Release();
					bgImageBitmap = bmp;
					bgImageFailed = false; bgImageErrorText[0] = 0;
					bgBitmapGen = renderer.deviceGeneration; bgDecodeMax = bgWantMax;
				} else {
					bgImageFailed = true;
					swprintf_s(bgImageErrorText, L"Image failed to load (0x%08X)", (unsigned)imgHr);
					driver.DebugLog("BGIMG", "bitmap wrap failed hr=0x%08X wasCache=%d", (unsigned)imgHr, bgReadWasCache ? 1 : 0);
				}
			} else {
				bgImageFailed = true;
				swprintf_s(bgImageErrorText, L"Image failed to load (0x8007006E)");
				driver.DebugLog("BGIMG", "decode failed wasCache=%d", bgReadWasCache ? 1 : 0);
				// a corrupt cache should not kill the image: drop it and retry once from the source path
				if (bgReadWasCache && !bgRetriedPath) {
					bgRetriedPath = true;
					DeleteFileW(GetBgCachePath().c_str());
					bgImageLoaded = false; bgImageFailed = false;
				}
			}
			// remember the decode in RAM so a device reset can re-wrap it instantly
			if (bgReadOk && bgImageBitmap) {
				bgLastPixels = std::move(bgPixels);
				bgLastW = bgPixelW; bgLastH = bgPixelH;
			}
			bgPixels.clear();
			bgPixels.shrink_to_fit();
			bgPixelW = bgPixelH = 0;
		}
		else if (!bgReadThread.joinable()) {
			// local cache first - it never touches the network
			std::wstring cache = GetBgCachePath();
			if (GetFileAttributesW(cache.c_str()) != INVALID_FILE_ATTRIBUTES) {
				driver.DebugLog("BGIMG", "kicking cache read: %S", cache.c_str());
				KickBgRead(cache);
			}
			else {
				driver.DebugLog("BGIMG", "no cache, kicking path read: %S", bgImagePath.c_str());
				KickBgRead(bgImagePath);
			}
		}
	}
	accentAnimT += deltaTime;
	UpdateAccentAnimation();

	if (autoStartEnabled && !driver.isConnected) {
		autoStartRetryTimer -= deltaTime;
		if (autoStartRetryTimer <= 0.0f) {
			autoStartRetryCount++;
			autoStartRetryTimer = autoStartRetryCount < 8 ? 1.5f : 5.0f;
			StartDriverService();
		}
	}

	if (settingsDebounceT > 0.0f) {
		settingsDebounceT -= deltaTime;
		if (settingsDebounceT <= 0.0f)
			ApplyAllSettings();
	}

	if (pendingStartupSettingsTimer >= 0.0f) {
		pendingStartupSettingsTimer -= deltaTime;
		if (pendingStartupSettingsTimer <= 0.0f) {
			if (driver.isConnected) {
				pendingStartupSettingsTimer = -1.0f;
				SendStartupSettingsToDriver();
			} else {
				pendingStartupSettingsTimer = 0.3f;
			}
		}
	}

	DriverBridge::TabletInfo tiResync = driver.GetTabletInfo();
	if (pendingTabletInfoResync && driver.isConnected &&
	    tiResync.width > 1.0f && tiResync.height > 1.0f) {
		bool changed = (fabsf(tiResync.width  - lastSeenTabletWidth)  > 0.01f) ||
		               (fabsf(tiResync.height - lastSeenTabletHeight) > 0.01f);
		lastSeenTabletWidth  = tiResync.width;
		lastSeenTabletHeight = tiResync.height;
		if (changed) {
			ApplyAllSettings();
			pendingTabletInfoResync = false;
		}
	}

	{
		std::lock_guard<std::mutex> lock(driver.trailMutex);
		for (auto& p : driver.trail) p.age += deltaTime;

		while (!driver.trail.empty() && driver.trail.front().age > 3.0f)
			driver.trail.erase(driver.trail.begin());
	}

	renderer.BeginFrame();
	DrawBackground();

	// any modal overlay blocks ALL input to the UI behind it (header included)
	bool modalOpen = pluginManagerOpen || pluginSourceEditorOpen || updateModalOpen || calibrationOpen ||
		vmultiMissingModalOpen || bgUrlModalOpen || runtimeMissingModalOpen;
	bool frameClick = mouseClicked;
	bool frameDown = mouseDown;
	if (modalOpen) {
		mouseClicked = false;
		mouseDown = false; // block drags through the overlay too
	}
	DrawHeader();

	int oldTab = sidebar.activeIndex;
	sidebar.Update(mouseX, mouseY, mouseClicked, deltaTime);
	sidebar.Draw(renderer);

	if (sidebar.activeIndex != oldTab && oldTab >= 0) {
		prevTab = oldTab;
		tabSpringT = 0.0f;
		tabSpringV = 0.0f;
		tabSlideOffset = (sidebar.activeIndex > oldTab) ? 40.0f : -40.0f;
		openActionDropdown = -1;
		capturingActionHotkey = -1;
		openButtonDropdown = -1;
		capturingButtonMap = -1;
	}
	// slightly underdamped spring: egui-style glide with a hint of overshoot
	{
		float dt = deltaTime;
		if (dt > 0.05f) dt = 0.05f;
		if (Theme::Anim::Speed <= 0.0f) {
			// animations off: land immediately
			tabSpringT = 1.0f;
			tabSpringV = 0.0f;
		}
		// stiffness scales with the animation mode: Full native, Calm ~3x slower
		float animScale = (Theme::Anim::Speed > 0.0f) ? (Theme::Anim::Speed / 8.0f) : 1.0f;
		const float k = 170.0f * animScale * animScale;
		const float c = 2.0f * sqrtf(k) * 0.8f;
		for (int i = 0; i < 2; i++) {
			tabSpringV += (k * (1.0f - tabSpringT) - c * tabSpringV) * dt * 0.5f;
			tabSpringT += tabSpringV * dt * 0.5f;
		}
		if (tabSpringT > 1.0f && tabSpringV > -0.01f && tabSpringV < 0.01f) {
			tabSpringT = 1.0f;
			tabSpringV = 0.0f;
		}
	}
	float easeT = tabSpringT;
	tabFadeAlpha = Clamp(easeT, 0.0f, 1.0f);
	float currentSlide = tabSlideOffset * (1.0f - easeT);

	BeginClipContent();
	D2D1_MATRIX_3X2_F oldTransform;
	if (renderer.pRT) renderer.pRT->GetTransform(&oldTransform);
	if (renderer.pRT) renderer.pRT->SetTransform(
		D2D1::Matrix3x2F::Translation(0, currentSlide) * oldTransform);

	switch (sidebar.activeIndex) {
	case 0: DrawAreaPanel(); break;
	case 1: DrawFilterPanel(); break;
	case 2: DrawSettingsPanel(); break;
	case 3: DrawConsolePanel(); break;
	case 4: DrawDoctorPanel(); break;
	case 5: DrawBrushPanel(); break;
	case 6: DrawAboutPanel(); break;
	}

	if (renderer.pRT) renderer.pRT->SetTransform(oldTransform);
	EndClipContent();
	// input stays blocked until after the scrollbar; modals restore it below

	{
		float contentH = 0, scrollY = 0;
		float* scrollPtr = nullptr;
		switch (sidebar.activeIndex) {
		case 0: contentH = areaContentH; scrollY = areaScrollY; scrollPtr = &areaScrollY; break;
		case 1: contentH = filterContentH; scrollY = filterScrollY; scrollPtr = &filterScrollY; break;
		case 2: contentH = settingsContentH; scrollY = settingsScrollY; scrollPtr = &settingsScrollY; break;
		case 4: contentH = doctorContentH; scrollY = doctorScrollY; scrollPtr = &doctorScrollY; break;
	case 5: contentH = brushContentH; scrollY = brushScrollY; scrollPtr = &brushScrollY; break;
			break;
		}
		float visibleH = GetContentAreaBottom() - GetContentAreaTop();
		if (contentH > visibleH + 1.0f && visibleH > 10.0f) {
			float trackX = Theme::Runtime::WindowWidth - 6.0f;
			float trackY = GetContentAreaTop() + 2.0f;
			float trackH = visibleH - 4.0f;
			float thumbRatio = visibleH / contentH;
			float thumbH = trackH * thumbRatio;
			if (thumbH < 20.0f) thumbH = 20.0f;
			float maxScroll = contentH - visibleH;
			float scrollRatio = (maxScroll > 0) ? (scrollY / maxScroll) : 0;
			float thumbY = trackY + (trackH - thumbH) * scrollRatio;

			D2D1_COLOR_F trackCol = Theme::BorderSubtle();
			trackCol.a = 0.15f;
			renderer.FillRoundedRect(trackX, trackY, 4.0f, trackH, 2.0f, trackCol);

			if (scrollPtr && mouseClicked && PointInRect(mouseX, mouseY, trackX - 4.0f, trackY, 12.0f, trackH)) {
				float clickRatio = (mouseY - trackY) / trackH;
				*scrollPtr = maxScroll * clickRatio;
				ClampScrollOffsets();
			}

			bool thumbHovered = PointInRect(mouseX, mouseY, trackX - 4.0f, thumbY, 12.0f, thumbH);
			D2D1_COLOR_F thumbCol = (isDragScrolling || thumbHovered) ? Theme::AccentPrimary() : Theme::TextMuted();
			thumbCol.a = (isDragScrolling || thumbHovered) ? 0.6f : 0.3f;
			renderer.FillRoundedRect(trackX, thumbY, 4.0f, thumbH, 2.0f, thumbCol);
		}
	}

	DrawStatusBar();

	// animated GIF: advance the frame
	if (bgIsGif && !bgGifBitmaps.empty() && !perfMode) {
		UINT delay = bgGifDelays[bgGifFrame];
		if (delay < 20) delay = 20;
		bgGifElapsed += deltaTime * 1000.0;
		while (bgGifElapsed >= (double)delay) {
			bgGifElapsed -= (double)delay;
			bgGifFrame = (bgGifFrame + 1) % (int)bgGifBitmaps.size();
			delay = bgGifDelays[bgGifFrame];
			if (delay < 20) delay = 20;
		}
	}

	ID2D1Bitmap* bgDraw = bgIsGif ?
		((!bgGifBitmaps.empty() && !perfMode) ? bgGifBitmaps[bgGifFrame] : nullptr) :
		bgImageBitmap;

	if (bgDraw && !perfMode) {
		// cover mode: fill the window, crop the overflow, keep the aspect - no stretching
		float winW = (float)Theme::Runtime::WindowWidth, winH = (float)Theme::Runtime::WindowHeight;
		D2D1_SIZE_F bs = bgDraw->GetSize();
		if (bs.width > 0.0f && bs.height > 0.0f) {
			float s = fmaxf(winW / bs.width, winH / bs.height);
			float dw = bs.width * s, dh = bs.height * s;
			renderer.DrawBitmap(bgDraw, (winW - dw) * 0.5f, (winH - dh) * 0.5f, dw, dh, bgImageOpacity.value / 100.0f);
		}
	}
	// restore input for ALL modals - must be BEFORE any modal draws
	if (modalOpen) {
		mouseClicked = frameClick;
		mouseDown = frameDown;
		Tooltip::visible = false; Tooltip::text = nullptr; // no tooltips through the overlay
	}
	if (pluginManagerOpen)
		DrawPluginManagerModal();
	if (pluginSourceEditorOpen)
		DrawPluginSourceModal();
	if (updateModalOpen)
		DrawUpdateModal();

	if (runtimeMissingModalOpen)
		DrawRuntimeMissingModal();
	if (bgUrlModalOpen)
		DrawBgUrlModal();
if (vmultiMissingModalOpen)
		DrawVMultiMissingModal();
	if (calibrationOpen)
		DrawCalibrationModal();
	if (!modalOpen)
		Tooltip::Draw(renderer);
	renderer.EndFrame();

	mouseClicked = false;
	scrollDelta = 0;
}

void AetherApp::UpdateControls() {}

void AetherApp::ApplyAllSettings() {
	if (!driver.isConnected) {
		AutoSaveConfig();
		return;
	}

	char cmd[256];
	ClampScreenArea();

	sprintf_s(cmd, "DesktopSize %.0f %.0f", detectedScreenW, detectedScreenH);
	driver.SendCommand(cmd);
	SendStaticMonitorInfoToDriver();

	{
		float actualScreenX = area.screenX.value + virtualScreenX;
		float actualScreenY = area.screenY.value + virtualScreenY;
		sprintf_s(cmd, "ScreenArea %.0f %.0f %.0f %.0f",
			area.screenWidth.value, area.screenHeight.value,
			actualScreenX, actualScreenY);
		driver.SendCommand(cmd);
	}

	// unknown tablet dims (fresh connect): the 95mm fallback clamp would corrupt
	// a Center Y saved for a larger tablet - skip until real dims arrive
	{
		DriverBridge::TabletInfo ti = driver.GetTabletInfo();
		if (ti.width > 1.0f && ti.height > 1.0f)
			ClampTabletAreaToFull(ti.width, ti.height);
	}
	sprintf_s(cmd, "TabletArea %.2f %.2f %.2f %.2f",
		area.tabletWidth.value, area.tabletHeight.value,
		area.tabletX.value, area.tabletY.value);
	driver.SendCommand(cmd);

	sprintf_s(cmd, "Rotate %.1f", area.rotation.value);
	driver.SendCommand(cmd);

	const char* modes[] = { "Mode Absolute", "Mode Relative", "Mode Digitizer", "Mode RawAbsolute" };
	driver.SendCommand(modes[outputMode.selected]);

	sprintf_s(cmd, "Sensitivity %.4f", area.screenWidth.value / area.tabletWidth.value);
	driver.SendCommand(cmd);

	driver.SendCommand("UpdateMonitorInfo");

	sprintf_s(cmd, "ButtonMap %d %d %d",
		buttonTip.selected, buttonBottom.selected, buttonTop.selected);
	driver.SendCommand(cmd);

	driver.SendCommand(areaClipping.value ? "AreaClipping on" : "AreaClipping off");
	driver.SendCommand(areaLimiting.value ? "AreaLimiting on" : "AreaLimiting off");

	sprintf_s(cmd, "TipThreshold %.0f", tipThreshold.value);
	driver.SendCommand(cmd);

	sprintf_s(cmd, "Overclock %s %.0f", overclockEnabled.value ? "on" : "off", overclockHz.value);
	driver.SendCommand(cmd);
	sprintf_s(cmd, "PenRateLimit %s %.0f", penRateLimitEnabled.value ? "on" : "off", penRateLimitHz.value);
	driver.SendCommand(cmd);

	SendFilterSettings();
	SendPluginSettings();

	SendActionHotkeysToDriver();

	AutoSaveConfig();
}

void AetherApp::SendLiveAreaUpdate() {
	// cheap live push during slider drags: just the mapping values, no
	// filter/hotkey/monitor flood and no disk write - the full push is debounced
	if (!driver.isConnected) return;
	char cmd[256];
	sprintf_s(cmd, "ScreenArea %.0f %.0f %.0f %.0f",
		area.screenWidth.value, area.screenHeight.value,
		area.screenX.value + virtualScreenX, area.screenY.value + virtualScreenY);
	driver.SendCommand(cmd);
	sprintf_s(cmd, "TabletArea %.2f %.2f %.2f %.2f",
		area.tabletWidth.value, area.tabletHeight.value,
		area.tabletX.value, area.tabletY.value);
	driver.SendCommand(cmd);
	sprintf_s(cmd, "Sensitivity %.4f", area.screenWidth.value / area.tabletWidth.value);
	driver.SendCommand(cmd);
}

std::wstring AetherApp::GetConfigDirectory() {
	wchar_t exePathW[MAX_PATH] = {};
	GetModuleFileNameW(NULL, exePathW, MAX_PATH);
	std::wstring dir(exePathW);
	size_t last = dir.find_last_of(L'\\');
	if (last != std::wstring::npos)
		dir = dir.substr(0, last + 1);
	return dir + L"config\\";
}

std::wstring AetherApp::GetConfigPath() {
	return GetConfigDirectory() + L"_autosave.cfg";
}

void AetherApp::SendFilterSettings() {
	if (!driver.isConnected)
		return;

	char cmd[256];

	
	if (filters.smoothingEnabled.value) {
		sprintf_s(cmd, "SmoothingInterval %d", (int)filters.smoothingInterval.value);
		driver.SendCommand(cmd);
		sprintf_s(cmd, "Smoothing %.2f", filters.smoothingLatency.value);
		driver.SendCommand(cmd);
	} else {
		driver.SendCommand("Smoothing off");
	}

	
	sprintf_s(cmd, "AntichatterEnabled %d", filters.antichatterEnabled.value ? 1 : 0);
	driver.SendCommand(cmd);
	if (filters.antichatterEnabled.value) {
		sprintf_s(cmd, "AntichatterStrength %.2f", filters.antichatterStrength.value);
		driver.SendCommand(cmd);
		sprintf_s(cmd, "AntichatterMultiplier %.2f", filters.antichatterMultiplier.value);
		driver.SendCommand(cmd);
	}

	
	if (filters.noiseEnabled.value) {
		sprintf_s(cmd, "Noise %.0f %.4f %.0f",
			filters.noiseBuffer.value, filters.noiseThreshold.value,
			filters.noiseIterations.value);
		driver.SendCommand(cmd);
	} else {
		driver.SendCommand("Noise off");
	}

	
	if (filters.reconstructorEnabled.value) {
		
		float rs = filters.reconStrength.value;
		float curved = rs * rs * (3.0f - 2.0f * rs);
		sprintf_s(cmd, "Reconstructor %.4f %.4f %.4f %.4f", curved, filters.reconSmooth.value, filters.reconReverseEma.value, 0.0f);
		driver.SendCommand(cmd);
	} else {
		driver.SendCommand("Reconstructor off");
	}

	
	if (filters.temporalEnabled.value) {
		sprintf_s(cmd, "Temporal %.4f %.4f %.4f %.4f",
			filters.temporalPrediction.value, filters.temporalSmoothing.value,
			filters.temporalReverseEma.value, filters.temporalFollow.value);
		driver.SendCommand(cmd);
	} else {
		driver.SendCommand("Temporal off");
	}

	
	if (filters.predictionEnabled.value) {
		sprintf_s(cmd, "PredictionEnabled 1");
		driver.SendCommand(cmd);
		sprintf_s(cmd, "PredictionStrength %.4f", filters.predictionStrength.value);
		driver.SendCommand(cmd);
		sprintf_s(cmd, "PredictionSharpness %.4f", filters.predictionSharpness.value);
		driver.SendCommand(cmd);
	} else {
		driver.SendCommand("PredictionEnabled 0");
	}

	
	if (filters.jitterStabEnabled.value) {
		sprintf_s(cmd, "JitterStabilizer on %.4f %.4f",
			filters.jitterStabRadius.value, filters.jitterStabRelease.value);
		driver.SendCommand(cmd);
	} else {
		driver.SendCommand("JitterStabilizer off");
	}

	
	if (filters.lazyMouseEnabled.value) {
		sprintf_s(cmd, "LazyMouse on %.4f %.4f",
			filters.lazyMouseRadius.value, filters.lazyMouseSmooth.value);
		driver.SendCommand(cmd);
	} else {
		driver.SendCommand("LazyMouse off");
	}

	
	if (filters.pressureCurveEnabled.value) {
		sprintf_s(cmd, "PressureCurve on %.4f %.4f %.4f",
			filters.pressureExponent.value, filters.pressureMin.value, filters.pressureMax.value);
		driver.SendCommand(cmd);
	} else {
		driver.SendCommand("PressureCurve off");
	}

	
	if (aether.enabled.value) {
		driver.SendCommand("AetherSmooth on");
		sprintf_s(cmd, "AS_Stabilizer %d %.4f %.6f",
			aether.stabilizerEnabled.value ? 1 : 0,
			aether.stabilizerStability.value, aether.stabilizerSensitivity.value);
		driver.SendCommand(cmd);
		sprintf_s(cmd, "AS_Snapping %d %.4f %.4f",
			aether.snappingEnabled.value ? 1 : 0,
			aether.snappingInner.value, aether.snappingOuter.value);
		driver.SendCommand(cmd);
	} else {
		driver.SendCommand("AetherSmooth off");
	}

}


void AetherApp::EnsureConfigDirectory() {
	std::wstring dir = GetConfigDirectory();
	CreateDirectoryW(dir.c_str(), nullptr);
}

void AetherApp::RefreshConfigFiles() {
	EnsureConfigDirectory();
	std::wstring active = activeConfigPath.empty() ? GetConfigPath() : activeConfigPath;
	std::wstring selectedPath;
	if (selectedConfigIndex >= 0 && selectedConfigIndex < (int)configEntries.size()) {
		selectedPath = configEntries[selectedConfigIndex].path;
	}
	configEntries.clear();

	std::wstring pattern = GetConfigDirectory() + L"*.cfg";
	WIN32_FIND_DATAW data = {};
	HANDLE find = FindFirstFileW(pattern.c_str(), &data);
	if (find != INVALID_HANDLE_VALUE) {
		do {
			if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
				if (_wcsicmp(data.cFileName, L"_autosave.cfg") == 0)
					continue;
				ConfigEntry entry;
				entry.name = data.cFileName;
				entry.path = GetConfigDirectory() + data.cFileName;
				configEntries.push_back(entry);
			}
		} while (FindNextFileW(find, &data));
		FindClose(find);
	}

	std::sort(configEntries.begin(), configEntries.end(), [](const ConfigEntry& a, const ConfigEntry& b) {
		return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
	});

	selectedConfigIndex = -1;
	if (!selectedPath.empty()) {
		for (int i = 0; i < (int)configEntries.size(); i++) {
			if (_wcsicmp(configEntries[i].path.c_str(), selectedPath.c_str()) == 0) {
				selectedConfigIndex = i;
				break;
			}
		}
	}
	LoadAutosaveFlags();
	for (int i = 0; i < (int)configEntries.size(); i++) {
		if (selectedConfigIndex < 0 && _wcsicmp(configEntries[i].path.c_str(), active.c_str()) == 0) {
			selectedConfigIndex = i;
			break;
		}
	}
	if (selectedConfigIndex < 0 && !configEntries.empty()) {
		selectedConfigIndex = 0;
	}
}

void AetherApp::AutoSaveConfig() {
	TrackSettingsUndo();
	EnsureConfigDirectory();

	if (suppressNamedAutosave) {
		suppressNamedAutosave = false;
		SaveConfig(GetConfigPath());
		SaveLastLoadedMarker();
		RefreshConfigFiles();
		return;
	}

	if (!activeConfigPath.empty() && IsConfigAutosaveEnabled(activeConfigPath))
		SaveConfig(activeConfigPath);
	SaveConfig(GetConfigPath());

	SaveLastLoadedMarker();
	RefreshConfigFiles();
}

void AetherApp::AutoLoadConfig() {
	EnsureConfigDirectory();

	LoadAppProfiles();

	std::wstring lastNamed = ReadLastLoadedMarker();
	driver.DebugLog("CFG", "AutoLoad: marker=[%S] len=%u", lastNamed.c_str(), (unsigned)lastNamed.size());
	if (!lastNamed.empty()) {
		DWORD nattrs = GetFileAttributesW(lastNamed.c_str());
		driver.DebugLog("CFG", "named attrs=0x%08X", (unsigned)nattrs);
		if (nattrs != INVALID_FILE_ATTRIBUTES && !(nattrs & FILE_ATTRIBUTE_DIRECTORY)) {
			activeConfigPath = lastNamed;
			loadingFromFile = true;
			LoadConfig(activeConfigPath);
			loadingFromFile = false;
			suppressNamedAutosave = true;
			RefreshConfigFiles();
			return;
		}
	}

	std::wstring path = GetConfigPath();
	DWORD attrs = GetFileAttributesW(path.c_str());
	driver.DebugLog("CFG", "autosave attrs=0x%08X [%S]", (unsigned)attrs, path.c_str());
	if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
		activeConfigPath.clear();
		loadingFromFile = true;
		LoadConfig(path);
		loadingFromFile = false;
	}
	RefreshConfigFiles();
}

std::wstring AetherApp::GetLastLoadedMarkerPath() {
	return GetConfigDirectory() + L"_last_loaded.txt";
}

std::wstring AetherApp::GetAutosaveFlagsPath() {
	return GetConfigDirectory() + L"_autosave_flags.txt";
}

bool AetherApp::IsConfigAutosaveEnabled(const std::wstring& configPath) {
	for (const auto& e : configEntries) {
		if (_wcsicmp(e.path.c_str(), configPath.c_str()) == 0)
			return e.autoSave;
	}
	return true;
}

void AetherApp::LoadAutosaveFlags() {
	std::wstring path = GetAutosaveFlagsPath();
	FILE* f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz <= 0 || sz > 64 * 1024) { fclose(f); return; }
	std::string buf(sz, 0);
	fread(buf.data(), 1, sz, f);
	fclose(f);

	std::istringstream iss(buf);
	std::string line;
	while (std::getline(iss, line)) {
		size_t tab = line.find('\t');
		if (tab == std::string::npos) continue;
		std::string namePart = line.substr(0, tab);
		std::string flagPart = line.substr(tab + 1);
		int cw = MultiByteToWideChar(CP_UTF8, 0, namePart.c_str(), -1, nullptr, 0);
		if (cw <= 0) continue;
		std::wstring wname(cw - 1, 0);
		MultiByteToWideChar(CP_UTF8, 0, namePart.c_str(), -1, wname.data(), cw);
		bool enabled = (flagPart.find("1") != std::string::npos);
		for (auto& e : configEntries) {
			size_t slash = e.path.find_last_of(L"\\/");
			std::wstring ename = (slash == std::wstring::npos) ? e.path : e.path.substr(slash + 1);
			if (_wcsicmp(ename.c_str(), wname.c_str()) == 0)
				e.autoSave = enabled;
		}
	}
}

void AetherApp::SaveAutosaveFlags() {
	EnsureConfigDirectory();
	std::wstring path = GetAutosaveFlagsPath();
	FILE* f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return;
	for (const auto& e : configEntries) {
		size_t slash = e.path.find_last_of(L"\\/");
		std::wstring ename = (slash == std::wstring::npos) ? e.path : e.path.substr(slash + 1);
		int cb = WideCharToMultiByte(CP_UTF8, 0, ename.c_str(), -1, nullptr, 0, nullptr, nullptr);
		if (cb <= 0) continue;
		std::string utf8(cb - 1, 0);
		WideCharToMultiByte(CP_UTF8, 0, ename.c_str(), -1, utf8.data(), cb, nullptr, nullptr);
		std::string line = utf8 + "\t" + (e.autoSave ? "1" : "0") + "\n";
		fwrite(line.data(), 1, line.size(), f);
	}
	fclose(f);
}

void AetherApp::SaveLastLoadedMarker() {
	EnsureConfigDirectory();
	std::wstring marker = GetLastLoadedMarkerPath();
	if (activeConfigPath.empty()) {

		DeleteFileW(marker.c_str());
		return;
	}
	FILE* f = nullptr;
	if (_wfopen_s(&f, marker.c_str(), L"wb") != 0 || !f)
		return;
	int cb = WideCharToMultiByte(CP_UTF8, 0, activeConfigPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
	if (cb > 0) {
		std::string utf8(cb - 1, '\0');
		WideCharToMultiByte(CP_UTF8, 0, activeConfigPath.c_str(), -1, utf8.data(), cb, nullptr, nullptr);
		fwrite(utf8.data(), 1, utf8.size(), f);
	}
	fclose(f);
}

std::wstring AetherApp::ReadLastLoadedMarker() {
	std::wstring marker = GetLastLoadedMarkerPath();
	FILE* f = nullptr;
	if (_wfopen_s(&f, marker.c_str(), L"rb") != 0 || !f)
		return {};
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	std::string buf;
	if (size > 0 && size < 32 * 1024) {
		buf.resize((size_t)size);
		fread(buf.data(), 1, (size_t)size, f);
	}
	fclose(f);
	while (!buf.empty() && (buf.back() == '\n' || buf.back() == '\r' ||
	                        buf.back() == '\t' || buf.back() == ' '))
		buf.pop_back();
	if (buf.empty()) return {};
	int cw = MultiByteToWideChar(CP_UTF8, 0, buf.c_str(), -1, nullptr, 0);
	if (cw <= 0) return {};
	std::wstring out(cw - 1, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, buf.c_str(), -1, out.data(), cw);
	return out;
}

void AetherApp::PrepareModalDialog() {
	if (hWnd && GetCapture() == hWnd)
		ReleaseCapture();
	mouseDown = false;
	mouseClicked = false;
	isDragScrolling = false;
	isPluginCatalogDragScrolling = false;
	isDraggingArea = false;
	middleMouseDown = false;
	rightMouseDown = false;
}

void AetherApp::SyncLoadedControlVisuals() {
	auto syncSlider = [](Slider& slider) {
		slider.value = Clamp(slider.value, slider.minVal, slider.maxVal);
		slider.animValue = slider.value;
		slider.editMode = false;
		slider.isDragging = false;
		slider.isMouseDraggingText = false;
		slider.ClearSelection();
	};
	auto syncToggle = [](Toggle& toggle) {
		toggle.animT = toggle.value ? 1.0f : 0.0f;
	};

	Slider* sliders[] = {
		&area.tabletWidth, &area.tabletHeight, &area.tabletX, &area.tabletY,
		&area.screenWidth, &area.screenHeight, &area.screenX, &area.screenY,
		&area.rotation, &area.aspectRatio,
		&dpiScale, &tipThreshold, &overclockHz, &penRateLimitHz,
		&filters.smoothingLatency, &filters.smoothingInterval,
		&filters.noiseBuffer, &filters.noiseThreshold, &filters.noiseIterations,
		&filters.reconStrength, &filters.reconSmooth, &filters.reconReverseEma,
		&filters.predictionStrength, &filters.predictionSharpness,
		&filters.lazyMouseRadius, &filters.lazyMouseSmooth, &filters.pressureExponent, &filters.pressureMin, &filters.pressureMax,
		&aether.stabilizerStability, &aether.stabilizerSensitivity,
		&aether.snappingInner, &aether.snappingOuter
	};
	for (Slider* slider : sliders)
		syncSlider(*slider);

	Toggle* toggles[] = {
		&area.customValues, &area.autoCenter, &area.lockAspect,
		&forceFullArea, &areaClipping, &areaLimiting,
		&overclockEnabled, &penRateLimitEnabled,
		&filters.reconstructorEnabled, &filters.jitterStabEnabled, &filters.temporalEnabled, &filters.predictionEnabled,
		&aether.enabled, &aether.stabilizerEnabled,
		&visualizerToggle
	};
	for (Toggle* toggle : toggles)
		syncToggle(*toggle);

	for (PluginEntry& plugin : pluginEntries) {
		syncToggle(plugin.enabled);
		for (auto& option : plugin.options) {
			if (option.kind == PluginEntry::PluginOption::ToggleOption)
				syncToggle(option.toggle);
			else
				syncSlider(option.slider);
		}
	}
}

bool AetherApp::SaveConfigWithDialog() {
	PrepareModalDialog();
	EnsureConfigDirectory();
	wchar_t filePath[MAX_PATH] = {};
	wcscpy_s(filePath, L"default.cfg");
	if (!activeConfigPath.empty()) {
		size_t slash = activeConfigPath.find_last_of(L"\\/");
		std::wstring name = (slash == std::wstring::npos) ? activeConfigPath : activeConfigPath.substr(slash + 1);
		wcsncpy_s(filePath, name.c_str(), _TRUNCATE);
	}

	std::wstring dir = GetConfigDirectory();
	OPENFILENAMEW ofn = {};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = hWnd;
	ofn.lpstrFilter = L"Aether Config (*.cfg)\0*.cfg\0All Files (*.*)\0*.*\0";
	ofn.lpstrFile = filePath;
	ofn.nMaxFile = MAX_PATH;
	ofn.lpstrInitialDir = dir.c_str();
	ofn.lpstrDefExt = L"cfg";
	ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

	if (!GetSaveFileNameW(&ofn))
		return false;

	activeConfigPath = filePath;
	SaveConfig(activeConfigPath);
	RefreshConfigFiles();
	return true;
}

static std::wstring FormatHotkeyLabel(UINT mods, UINT vk) {
	if (vk == 0) return L"unbinded";
	std::wstring out;
	if (mods & MOD_CONTROL) out += L"Ctrl+";
	if (mods & MOD_ALT)     out += L"Alt+";
	if (mods & MOD_SHIFT)   out += L"Shift+";
	if (mods & MOD_WIN)     out += L"Win+";

	switch (vk) {
	case VK_F1:  out += L"F1";  return out;
	case VK_F2:  out += L"F2";  return out;
	case VK_F3:  out += L"F3";  return out;
	case VK_F4:  out += L"F4";  return out;
	case VK_F5:  out += L"F5";  return out;
	case VK_F6:  out += L"F6";  return out;
	case VK_F7:  out += L"F7";  return out;
	case VK_F8:  out += L"F8";  return out;
	case VK_F9:  out += L"F9";  return out;
	case VK_F10: out += L"F10"; return out;
	case VK_F11: out += L"F11"; return out;
	case VK_F12: out += L"F12"; return out;
	case VK_SPACE: out += L"Space"; return out;
	case VK_TAB:   out += L"Tab";   return out;
	case VK_BACK:  out += L"Back";  return out;
	case VK_INSERT: out += L"Ins";  return out;
	case VK_DELETE: out += L"Del";  return out;
	case VK_HOME:   out += L"Home"; return out;
	case VK_END:    out += L"End";  return out;
	case VK_PRIOR:  out += L"PgUp"; return out;
	case VK_NEXT:   out += L"PgDn"; return out;
	}
	if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
		out += (wchar_t)vk;
		return out;
	}
	wchar_t name[64] = {};
	UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
	if (GetKeyNameTextW((LONG)(sc << 16), name, 64) > 0)
		out += name;
	else
		out += L"?";
	return out;
}

std::wstring AetherApp::HotkeyLabelForSlot(int oneBasedIndex) const {
	if (oneBasedIndex < 1 || oneBasedIndex > kConfigHotkeyCount) return L"";
	const HotkeyBinding& b = configHotkeys[oneBasedIndex - 1];
	return FormatHotkeyLabel(b.mods, b.vk);
}

void AetherApp::ResetHotkeyDefaults() {
	for (int i = 0; i < kConfigHotkeyCount; ++i) {
		configHotkeys[i].mods = MOD_CONTROL | MOD_SHIFT;
		configHotkeys[i].vk   = 0x31 + i;
	}
	for (int i = 0; i < kActionHotkeyCount; ++i) {
		actionHotkeys[i].actionIndex = 0;
		actionHotkeys[i].mods = 0;
		actionHotkeys[i].vk = 0;
	}
}

void AetherApp::UnregisterConfigHotkeys() {
	if (!hWnd) return;
	for (int i = 1; i <= kConfigHotkeyCount; ++i)
		UnregisterHotKey(hWnd, 0xA000 + i);
}

void AetherApp::RegisterConfigHotkeys() {
	if (!hWnd) return;
	UnregisterConfigHotkeys();
	int ok = 0, fail = 0, skipped = 0;
	for (int i = 0; i < kConfigHotkeyCount; ++i) {
		const HotkeyBinding& b = configHotkeys[i];
		if (b.vk == 0) { ++skipped; continue; }
		if (RegisterHotKey(hWnd, 0xA001 + i, b.mods | MOD_NOREPEAT, b.vk))
			++ok;
		else
			++fail;
	}
	wchar_t buf[160];
	swprintf_s(buf, L"[Aether] Config hotkeys: ok=%d fail=%d skipped=%d\n", ok, fail, skipped);
	OutputDebugStringW(buf);
}

static const wchar_t* kActionHotkeyNames[] = {
	L"(none)",
	L"Rope Smoothing",
	L"Pressure Curve",
	L"Path Reconstruction",
	L"Stabilizer",
	L"Noise Reduction",
	L"Aether Glide",
	L"Smoothing",
	L"Antichatter",
	L"Temporal Resampler",
	L"Predictive Follow",
	L"Preset 1", L"Preset 2", L"Preset 3"
};
static const int kActionHotkeyNameCount = (int)(sizeof(kActionHotkeyNames) / sizeof(kActionHotkeyNames[0]));
static const char* kActionHotkeyCommands[] = {
	"",
	"Toggle LazyMouse",
	"Toggle PressureCurve",
	"Toggle Reconstructor",
	"Toggle JitterStabilizer",
	"Toggle NoiseReduction",
	"Toggle AetherSmooth",
	"Toggle Smoothing",
	"Toggle Antichatter",
	"Toggle TemporalResampler",
	"Toggle Prediction",
	"Preset 1", "Preset 2", "Preset 3"
};
static_assert(kActionHotkeyNameCount == (int)(sizeof(kActionHotkeyCommands) / sizeof(kActionHotkeyCommands[0])), "names/commands length mismatch");

std::wstring AetherApp::ActionHotkeyLabel(int slot) const {
	if (slot < 0 || slot >= kActionHotkeyCount) return L"";
	const ActionHotkey& h = actionHotkeys[slot];
	if (h.vk == 0) return L"unbinded";
	return FormatHotkeyLabel(h.mods, h.vk);
}

void AetherApp::SendActionHotkeysToDriver() {
	InstallActionHotkeyHook();
}

extern AetherApp app;

static BYTE g_hookKeyState[256] = {0};
static DWORD g_slotLastFireTick[AetherApp::kActionHotkeyCount] = {0};
static HHOOK g_actionHotkeyHook = NULL;
static HANDLE g_actionHotkeyThread = NULL;
static DWORD g_actionHotkeyThreadId = 0;
static std::atomic<bool> g_actionHotkeyThreadRunning(false);

static LRESULT CALLBACK AetherActionHotkeyHookProc(int code, WPARAM wParam, LPARAM lParam) {
	if (code == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
		KBDLLHOOKSTRUCT* kb = (KBDLLHOOKSTRUCT*)lParam;
		int vk = (int)kb->vkCode;
		if (vk != VK_CONTROL && vk != VK_LCONTROL && vk != VK_RCONTROL &&
			vk != VK_SHIFT && vk != VK_LSHIFT && vk != VK_RSHIFT &&
			vk != VK_MENU && vk != VK_LMENU && vk != VK_RMENU &&
			vk != VK_LWIN && vk != VK_RWIN) {
			if (vk >= 0 && vk < 256) {
				if (g_hookKeyState[vk]) return CallNextHookEx(NULL, code, wParam, lParam);
				g_hookKeyState[vk] = 1;
			}
			bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
			bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
			bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
			bool win   = ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000));
			UINT mods = 0;
			if (ctrl)  mods |= MOD_CONTROL;
			if (shift) mods |= MOD_SHIFT;
			if (alt)   mods |= MOD_ALT;
			if (win)   mods |= MOD_WIN;
			DWORD now = GetTickCount();
			for (int i = 0; i < AetherApp::kActionHotkeyCount; ++i) {
				const AetherApp::ActionHotkey& h = app.actionHotkeys[i];
				if (h.vk == (UINT)vk && h.mods == mods && h.actionIndex > 0) {
					if (now - g_slotLastFireTick[i] >= 200) {
						g_slotLastFireTick[i] = now;
						PostMessageW(app.hWnd, WM_APP + 7, (WPARAM)i, 0);
					}
					break;
				}
			}
		}
	}
	else if (code == HC_ACTION && (wParam == WM_KEYUP || wParam == WM_SYSKEYUP)) {
		KBDLLHOOKSTRUCT* kb = (KBDLLHOOKSTRUCT*)lParam;
		int vk = (int)kb->vkCode;
		if (vk >= 0 && vk < 256) g_hookKeyState[vk] = 0;
	}
	return CallNextHookEx(NULL, code, wParam, lParam);
}

static DWORD WINAPI ActionHotkeyHookThreadProc(LPVOID) {
	timeBeginPeriod(1);
	g_actionHotkeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, AetherActionHotkeyHookProc, GetModuleHandleW(nullptr), 0);
	wchar_t dbg[160];
	swprintf_s(dbg, L"[Aether] InstallActionHotkeyHook: hook=%p thread=%lu (err=%lu\n", (void*)g_actionHotkeyHook, GetCurrentThreadId(), GetLastError());
	OutputDebugStringW(dbg);

	MSG msg;
	while (g_actionHotkeyThreadRunning.load(std::memory_order_relaxed)) {
		if (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		} else {
			WaitMessage();
		}
	}

	if (g_actionHotkeyHook) {
		UnhookWindowsHookEx(g_actionHotkeyHook);
		g_actionHotkeyHook = NULL;
	}
	timeEndPeriod(1);
	return 0;
}

void AetherApp::InstallActionHotkeyHook() {
#if defined(_WIN32)
	if (g_actionHotkeyThread) return;
	g_actionHotkeyThreadRunning.store(true, std::memory_order_relaxed);
	g_actionHotkeyThread = CreateThread(nullptr, 0, ActionHotkeyHookThreadProc, nullptr, 0, &g_actionHotkeyThreadId);
#endif
}

void AetherApp::UninstallActionHotkeyHook() {
#if defined(_WIN32)
	if (g_actionHotkeyThread) {
		g_actionHotkeyThreadRunning.store(false, std::memory_order_relaxed);
		PostThreadMessageW(g_actionHotkeyThreadId, WM_QUIT, 0, 0);
		WaitForSingleObject(g_actionHotkeyThread, 2000);
		CloseHandle(g_actionHotkeyThread);
		g_actionHotkeyThread = NULL;
		g_actionHotkeyThreadId = 0;
	}
#endif
}

void AetherApp::FireActionHotkey(int slot) {
	if (slot < 0 || slot >= kActionHotkeyCount) return;
	const ActionHotkey& h = actionHotkeys[slot];
	if (h.actionIndex <= 0 || h.actionIndex >= kActionHotkeyNameCount) return;
	wchar_t dbg[160];
	swprintf_s(dbg, L"[Aether] FireActionHotkey slot=%d actionIndex=%d\n", slot, h.actionIndex);
	OutputDebugStringW(dbg);
	switch (h.actionIndex) {
		case 1: filters.lazyMouseEnabled.value       = !filters.lazyMouseEnabled.value;       break;
		case 2: filters.pressureCurveEnabled.value   = !filters.pressureCurveEnabled.value;   break;
		case 3: filters.reconstructorEnabled.value   = !filters.reconstructorEnabled.value;   break;
		case 4: filters.jitterStabEnabled.value      = !filters.jitterStabEnabled.value;      break;
		case 5: filters.noiseEnabled.value           = !filters.noiseEnabled.value;           break;
		case 6: aether.enabled.value                = !aether.enabled.value;                break;
				case 7: filters.smoothingEnabled.value       = !filters.smoothingEnabled.value;       break;
		case 8: filters.antichatterEnabled.value     = !filters.antichatterEnabled.value;     break;
		case 9: filters.temporalEnabled.value       = !filters.temporalEnabled.value;        break;
		case 10: filters.predictionEnabled.value      = !filters.predictionEnabled.value;      break;
		default: return;
	}
	ApplyAllSettings();
	AutoSaveConfig();
}

std::wstring AetherApp::GetAppProfilesPath() {
	return GetConfigDirectory() + L"_app_profiles.txt";
}

void AetherApp::SaveAppProfiles() {

	EnsureConfigDirectory();
	std::wstring path = GetAppProfilesPath();
	FILE* f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return;

	char header[64];
	sprintf_s(header, "AppProfilesEnabled=%d\n", appProfilesEnabled ? 1 : 0);
	fwrite(header, 1, strlen(header), f);

	for (const AppProfileEntry& e : appProfiles) {
		int cb1 = WideCharToMultiByte(CP_UTF8, 0, e.processName.c_str(), -1, nullptr, 0, nullptr, nullptr);
		int cb2 = WideCharToMultiByte(CP_UTF8, 0, e.configPath.c_str(),  -1, nullptr, 0, nullptr, nullptr);
		if (cb1 <= 1 || cb2 <= 1) continue;
		std::string s1(cb1 - 1, '\0'), s2(cb2 - 1, '\0');
		WideCharToMultiByte(CP_UTF8, 0, e.processName.c_str(), -1, s1.data(), cb1, nullptr, nullptr);
		WideCharToMultiByte(CP_UTF8, 0, e.configPath.c_str(),  -1, s2.data(), cb2, nullptr, nullptr);
		std::string line = "AppProfile=" + s1 + "|" + s2 + "\n";
		fwrite(line.data(), 1, line.size(), f);
	}
	fclose(f);
}

void AetherApp::LoadAppProfiles() {
	appProfiles.clear();
	appProfilesEnabled = false;
	std::wstring path = GetAppProfilesPath();
	FILE* f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return;

	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size <= 0) { fclose(f); return; }
	std::string buf(size, '\0');
	fread(buf.data(), 1, size, f);
	fclose(f);

	size_t pos = 0;
	while (pos < buf.size()) {
		size_t nl = buf.find('\n', pos);
		std::string line = buf.substr(pos, (nl == std::string::npos ? buf.size() : nl) - pos);
		pos = (nl == std::string::npos) ? buf.size() : nl + 1;
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
		if (line.empty() || line[0] == '#') continue;

		size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		std::string key = line.substr(0, eq);
		std::string val = line.substr(eq + 1);

		if (key == "AppProfilesEnabled") {
			appProfilesEnabled = (atoi(val.c_str()) != 0);
		}
		else if (key == "AppProfile") {
			size_t bar = val.find('|');
			if (bar == std::string::npos) continue;
			AppProfileEntry e;
			e.processName = Utf8ToWide(val.substr(0, bar));
			e.configPath  = Utf8ToWide(val.substr(bar + 1));
			if (!e.processName.empty() && !e.configPath.empty())
				appProfiles.push_back(e);
		}
	}
}

std::wstring AetherApp::GetForegroundProcessName() {
	HWND fg = GetForegroundWindow();
	if (!fg) return L"";
	DWORD pid = 0;
	GetWindowThreadProcessId(fg, &pid);
	if (!pid) return L"";
	HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!proc) return L"";
	wchar_t path[MAX_PATH] = {};
	DWORD sz = MAX_PATH;
	BOOL ok = QueryFullProcessImageNameW(proc, 0, path, &sz);
	CloseHandle(proc);
	if (!ok) return L"";
	std::wstring full = path;
	size_t slash = full.find_last_of(L"\\/");
	std::wstring name = (slash == std::wstring::npos) ? full : full.substr(slash + 1);
	for (auto& c : name) c = (wchar_t)towlower(c);
	return name;
}

void AetherApp::PollForegroundProcess() {
	DWORD tick = GetTickCount();
	if (tick - lastForegroundPollTick < 400) return;
	lastForegroundPollTick = tick;

	std::wstring name = GetForegroundProcessName();
	if (name.empty()) return;

	if (_wcsicmp(name.c_str(), L"aether.exe") != 0 &&
		_wcsicmp(name.c_str(), L"aethergui.exe") != 0) {
		lastForeignForeground = name;
	}

	if (!appProfilesEnabled || appProfiles.empty()) return;
	if (name == lastForegroundProcess) return;

	{
		wchar_t buf[256];
		swprintf_s(buf, L"[Aether] foreground changed: %s (was %s); %d profile(s) configured\n",
			name.c_str(),
			lastForegroundProcess.empty() ? L"<none>" : lastForegroundProcess.c_str(),
			(int)appProfiles.size());
		OutputDebugStringW(buf);
	}
	lastForegroundProcess = name;

	bool matched = false;
	for (const AppProfileEntry& e : appProfiles) {
		{
			wchar_t buf[300];
			swprintf_s(buf, L"[Aether]   check: profile=%s vs %s -> %s\n",
				e.processName.c_str(), name.c_str(),
				(_wcsicmp(e.processName.c_str(), name.c_str()) == 0) ? L"MATCH" : L"no");
			OutputDebugStringW(buf);
		}
		if (_wcsicmp(e.processName.c_str(), name.c_str()) != 0) continue;
		DWORD attrs = GetFileAttributesW(e.configPath.c_str());
		if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
			wchar_t buf[300];
			swprintf_s(buf, L"[Aether]   path missing: %s\n", e.configPath.c_str());
			OutputDebugStringW(buf);
			continue;
		}

		activeConfigPath  = e.configPath;
		loadingFromFile   = true;
		LoadConfig(activeConfigPath);
		loadingFromFile   = false;
		suppressNamedAutosave = true;
		ApplyAllSettings();
		SaveLastLoadedMarker();
		RefreshConfigFiles();
		wchar_t buf[300];
		swprintf_s(buf, L"[Aether]   LOADED profile for %s -> %s\n",
			name.c_str(), e.configPath.c_str());
		OutputDebugStringW(buf);
		matched = true;
		break;
	}
	if (!matched) {
		wchar_t buf[160];
		swprintf_s(buf, L"[Aether]   no profile matched %s\n", name.c_str());
		OutputDebugStringW(buf);
	}
}

void AetherApp::AddAppProfileFromForeground() {

	std::wstring name = lastForeignForeground;
	if (name.empty()) name = GetForegroundProcessName();
	if (name.empty()) return;

	for (AppProfileEntry& e : appProfiles) {
		if (_wcsicmp(e.processName.c_str(), name.c_str()) == 0) {
			e.configPath = activeConfigPath;
			SaveAppProfiles();
			return;
		}
	}
	AppProfileEntry e;
	e.processName = name;
	e.configPath  = activeConfigPath;
	appProfiles.push_back(e);
	SaveAppProfiles();
}

static const wchar_t* kCornerLabels[4] = {
	L"TOP-LEFT",
	L"BOTTOM-RIGHT",
	L"",
	L"",
};

void AetherApp::StartCalibration() {
	calibrationOpen = true;
	calibrationStep = 0;
	calibrationWaitingForLift = false;
	calibrationLastSeenValid = false;
	for (int i = 0; i < 4; ++i) {
		calibrationCapturedX[i] = 0;
		calibrationCapturedY[i] = 0;
	}
}

void AetherApp::TickCalibration() {
	if (!calibrationOpen) return;

	float px = driver.penX.load();
	float py = driver.penY.load();
	float pp = driver.penPressure.load();
	bool active = driver.penActive.load();

	if (!calibrationWaitingForLift) {
		if (active && pp > 0.05f) {
			calibrationLastSeenX = px;
			calibrationLastSeenY = py;
			calibrationLastSeenValid = true;
			calibrationWaitingForLift = true;
		}
	}
	else {

		if (active && pp > 0.05f) {
			calibrationLastSeenX = px;
			calibrationLastSeenY = py;
		}
		else {

			if (calibrationStep >= 0 && calibrationStep < 2) {
				calibrationCapturedX[calibrationStep] = calibrationLastSeenX;
				calibrationCapturedY[calibrationStep] = calibrationLastSeenY;
			}
			calibrationStep++;
			calibrationWaitingForLift = false;
			calibrationLastSeenValid = false;
			if (calibrationStep >= 2) {
				ApplyCalibrationResult();
				calibrationOpen = false;
			}
		}
	}
}

void AetherApp::ApplyCalibrationResult() {

	float minX = calibrationCapturedX[0], maxX = minX;
	float minY = calibrationCapturedY[0], maxY = minY;
	for (int i = 1; i < 2; ++i) {
		minX = std::min(minX, calibrationCapturedX[i]);
		maxX = std::max(maxX, calibrationCapturedX[i]);
		minY = std::min(minY, calibrationCapturedY[i]);
		maxY = std::max(maxY, calibrationCapturedY[i]);
	}
	float w = maxX - minX;
	float h = maxY - minY;
	if (w < 5.0f || h < 5.0f) return;

	// areaTablet.x/y are CENTER coords, not corners - midpoint of the two taps
	area.tabletX.value      = (minX + maxX) * 0.5f;
	area.tabletY.value      = (minY + maxY) * 0.5f;
	area.tabletWidth.value  = w;
	area.tabletHeight.value = h;
	ApplyAllSettings();
}

void AetherApp::DrawCalibrationModal() {
	if (!calibrationOpen) return;

	float W = clientWidth;
	float H = clientHeight;
	renderer.FillRect(0, 0, W, H, D2D1::ColorF(0, 0, 0, 0.55f));

	float modalW = 420.0f;
	float modalH = 260.0f;
	float mx = (W - modalW) * 0.5f;
	float my = (H - modalH) * 0.5f;
	renderer.FillRoundedRect(mx, my, modalW, modalH, 10, Theme::BgElevated());
	renderer.DrawRoundedRect(mx, my, modalW, modalH, 10, Theme::BorderAccent());

	renderer.DrawText(L"CORNER CALIBRATION", mx, my + 14, modalW, 24,
		Theme::TextPrimary(), renderer.pFontSmall, Renderer::AlignCenter);

	wchar_t step[64];
	if (calibrationStep < 2) {
		swprintf_s(step, L"Step %d of 2", calibrationStep + 1);
	}
	else {
		swprintf_s(step, L"Done");
	}
	renderer.DrawText(step, mx, my + 42, modalW, 18,
		Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignCenter);

	std::wstring prompt;
	if (calibrationStep < 2) {
		prompt = L"Press pen on the ";
		prompt += kCornerLabels[calibrationStep];
		prompt += L" corner of the tablet, then lift";
	}
	else {
		prompt = L"Applying calibration...";
	}
	renderer.DrawText(prompt.c_str(), mx + 20, my + 78, modalW - 40, 30,
		Theme::TextPrimary(), renderer.pFontSmall, Renderer::AlignCenter);

	if (calibrationWaitingForLift) {
		wchar_t live[96];
		swprintf_s(live, L"Holding... X=%.2f mm  Y=%.2f mm",
			calibrationLastSeenX, calibrationLastSeenY);
		renderer.DrawText(live, mx + 20, my + 118, modalW - 40, 24,
			Theme::AccentPrimary(), renderer.pFontSmall, Renderer::AlignCenter);
	}
	else if (calibrationStep < 2) {
		renderer.DrawText(L"Waiting for pen contact...", mx + 20, my + 118, modalW - 40, 24,
			Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignCenter);
	}

	for (int i = 0; i < calibrationStep && i < 2; ++i) {
		wchar_t row[96];
		swprintf_s(row, L"%s: (%.2f, %.2f)", kCornerLabels[i],
			calibrationCapturedX[i], calibrationCapturedY[i]);
		renderer.DrawText(row, mx + 30, my + 150 + i * 18.0f, modalW - 60, 18,
			Theme::TextSecondary(), renderer.pFontSmall);
	}

	float btnW = 120.0f, btnH = 28.0f;
	float bx = mx + modalW - btnW - 20.0f;
	float by = my + modalH - btnH - 16.0f;
	bool hover = PointInRect(mouseX, mouseY, bx, by, btnW, btnH);
	D2D1_COLOR_F bg = hover
		? Theme::Error()
		: D2D1::ColorF(Theme::Error().r, Theme::Error().g, Theme::Error().b, 0.18f);
	renderer.FillRoundedRect(bx, by, btnW, btnH, 6, bg);
	renderer.DrawRoundedRect(bx, by, btnW, btnH, 6,
		hover ? Theme::BorderAccent() : Theme::BorderSubtle());
	renderer.DrawText(L"Cancel", bx, by, btnW, btnH,
		hover ? D2D1::ColorF(0xFFFFFF) : Theme::TextPrimary(),
		renderer.pFontSmall, Renderer::AlignCenter);
	if (hover && mouseClicked) {
		calibrationOpen = false;
	}
}

bool AetherApp::LoadConfigByHotkey(int oneBasedIndex) {
	if (oneBasedIndex < 1) return false;
	int idx = oneBasedIndex - 1;
	if (idx >= (int)configEntries.size()) return false;

	const std::wstring path = configEntries[idx].path;
	DWORD attrs = GetFileAttributesW(path.c_str());
	if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY))
		return false;

	selectedConfigIndex = idx;
	activeConfigPath    = path;
	loadingFromFile     = true;
	LoadConfig(activeConfigPath);
	loadingFromFile     = false;
	suppressNamedAutosave = true;
	ApplyAllSettings();
	SaveLastLoadedMarker();
	RefreshConfigFiles();
	return true;
}

bool AetherApp::LoadConfigWithDialog() {
	PrepareModalDialog();
	EnsureConfigDirectory();
	wchar_t filePath[MAX_PATH] = {};
	std::wstring dir = GetConfigDirectory();
	OPENFILENAMEW ofn = {};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = hWnd;
	ofn.lpstrFilter = L"Aether Config (*.cfg)\0*.cfg\0All Files (*.*)\0*.*\0";
	ofn.lpstrFile = filePath;
	ofn.nMaxFile = MAX_PATH;
	ofn.lpstrInitialDir = dir.c_str();
	ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

	if (!GetOpenFileNameW(&ofn))
		return false;

	activeConfigPath = filePath;
	LoadConfig(activeConfigPath);
	ApplyAllSettings();
	RefreshConfigFiles();
	return true;
}

std::wstring AetherApp::GetPluginDirectory() const {
	wchar_t exePath[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, exePath, MAX_PATH);

	std::wstring dir(exePath);
	size_t slash = dir.find_last_of(L"\\/");
	if (slash != std::wstring::npos)
		dir = dir.substr(0, slash + 1);

	return dir + L"plugins\\";
}

static bool DeleteDirectoryTree(const std::wstring& dir) {
	WIN32_FIND_DATAW data = {};
	HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &data);
	if (find != INVALID_HANDLE_VALUE) {
		do {
			if (lstrcmpW(data.cFileName, L".") == 0 || lstrcmpW(data.cFileName, L"..") == 0)
				continue;

			std::wstring path = dir + L"\\" + data.cFileName;
			if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
				DeleteDirectoryTree(path);
			} else {
				SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
				DeleteFileW(path.c_str());
			}
		} while (FindNextFileW(find, &data));
		FindClose(find);
	}

	SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
	return RemoveDirectoryW(dir.c_str()) != 0 || GetLastError() == ERROR_FILE_NOT_FOUND;
}

void AetherApp::ConfigurePluginDefaults(PluginEntry& entry) {
	std::vector<PluginEntry::PluginOption> previousOptions = entry.options;
	entry.options.clear();

	auto restoreSlider = [&](PluginEntry::PluginOption& option) {
		for (const auto& previous : previousOptions) {
			if (previous.key == option.key) {
				option.slider.value = Clamp(previous.slider.value, option.slider.minVal, option.slider.maxVal);
				option.slider.animValue = option.slider.value;
				option.slider.format = previous.format.empty() ? L"%.2f" : previous.format.c_str();
				return;
			}
		}
	};
	auto restoreToggle = [&](PluginEntry::PluginOption& option) {
		for (const auto& previous : previousOptions) {
			if (previous.key == option.key) {
				option.toggle.value = previous.toggle.value;
				option.toggle.animT = previous.toggle.value ? 1.0f : 0.0f;
				return;
			}
		}
	};
	auto addSlider = [&](const char* key, const wchar_t* label, float minValue, float maxValue, float value, const wchar_t* format = L"%.2f") {
		PluginEntry::PluginOption option;
		option.kind = PluginEntry::PluginOption::SliderOption;
		option.key = key;
		option.label = label;
		option.slider.minVal = minValue;
		option.slider.maxVal = maxValue;
		option.slider.value = value;
		option.slider.animValue = value;
		option.slider.format = format;
		option.format = format;
		restoreSlider(option);
		entry.options.push_back(option);
	};
	auto addToggle = [&](const char* key, const wchar_t* label, bool value) {
		PluginEntry::PluginOption option;
		option.kind = PluginEntry::PluginOption::ToggleOption;
		option.key = key;
		option.label = label;
		option.toggle.value = value;
		option.toggle.animT = value ? 1.0f : 0.0f;
		restoreToggle(option);
		entry.options.push_back(option);
	};

	{
		std::wstring metadataName;
		std::wstring metadataDescription;
		std::vector<PluginOptionMetadata> metadataOptions;
		if (ReadAetherPluginMetadata(GetPluginDirectory() + entry.key, metadataName, metadataDescription, metadataOptions)) {
			if (!metadataName.empty())
				entry.name = metadataName;
			if (!metadataDescription.empty())
				entry.description = metadataDescription;
			for (const PluginOptionMetadata& metadata : metadataOptions) {
				if (metadata.type == 1) {
					addToggle(metadata.key.c_str(), metadata.label.c_str(), metadata.defaultValue > 0.5f);
				}
				else {
					const wchar_t* format = metadata.format.empty() ? L"%.2f" : metadata.format.c_str();
					addSlider(
						metadata.key.c_str(),
						metadata.label.c_str(),
						metadata.minValue,
						metadata.maxValue,
						Clamp(metadata.defaultValue, metadata.minValue, metadata.maxValue),
						format);
				}
			}
			if (!entry.options.empty())
				return;
		}
	}

	std::wstring identity = entry.key + L" " + entry.name + L" " + entry.dllName;
	if (WideContainsNoCase(identity, L"pleasant")) {
		entry.description = L"PleasantAim smoothing stack with lag removal, stabilizer, radial follow, debounce, and optional resampling.";
		addToggle("enableAntismoothing", L"Lag Removal", true);
		addSlider("antismoothing", L"Lag Strength", 0.1f, 2.0f, 0.6f);
		addToggle("enableSmoothing", L"Stabilizer", true);
		addSlider("stability", L"Stability", 0.01f, 20.0f, 1.0f);
		addSlider("speedSensitivity", L"Sensitivity", 0.0f, 1.0f, 0.015f, L"%.4f");
		addToggle("enableRadialFollow", L"Radial Follow", true);
		addSlider("radialInner", L"Inner Radius", 0.0f, 5.0f, 0.5f);
		addSlider("radialOuter", L"Outer Radius", 0.001f, 20.0f, 3.0f);
		addToggle("enableDebounce", L"Debounce", true);
		addSlider("debounceMs", L"Debounce (ms)", 0.0f, 100.0f, 5.0f);
		addToggle("enableResampling", L"Resampling", false);
		addSlider("outputFrequency", L"Output Hz", 60.0f, 2000.0f, 1000.0f, L"%.0f");
	}
	else if (WideContainsNoCase(identity, L"hawkusmoothing")) {
		entry.description = L"Hawku-style latency smoothing for steadier cursor movement.";
		addSlider("latency", L"Latency (ms)", 0.0f, 30.0f, 2.0f);
	}
	else if (WideContainsNoCase(identity, L"hawkunoise")) {
		entry.description = L"Hawku geometric-median noise reduction for tablet jitter.";
		addSlider("samples", L"Samples", 0.0f, 64.0f, 10.0f, L"%.0f");
		addSlider("threshold", L"Distance Threshold", 0.0f, 10.0f, 0.5f);
	}
	else if (WideContainsNoCase(identity, L"devocub")) {
		addSlider("latency", L"Latency (ms)", 0.0f, 30.0f, 2.0f);
		addSlider("strength", L"Strength", 0.0f, 10.0f, 3.0f);
		addSlider("multiplier", L"Multiplier", 0.0f, 5.0f, 1.0f);
		addSlider("offsetX", L"Offset X", -5.0f, 5.0f, 0.0f);
		addSlider("offsetY", L"Offset Y", -5.0f, 5.0f, 1.0f);
		addToggle("prediction", L"Predictive Follow", false);
		addSlider("predictionStrength", L"Predictive Follow Strength", 0.0f, 5.0f, 1.1f);
		addSlider("predictionSharpness", L"Prediction Sharpness", 0.0f, 5.0f, 1.0f);
		addSlider("predictionOffsetX", L"Prediction Offset X", 0.0f, 10.0f, 3.0f);
		addSlider("predictionOffsetY", L"Prediction Offset Y", -2.0f, 2.0f, 0.3f);
	}
	else {
		entry.description = L"Native Aether DLL plugin. This plugin did not expose option metadata, so only enable state is available.";
	}
}

void AetherApp::RefreshPluginList() {
	std::vector<PluginEntry> previousEntries = pluginEntries;
	pluginEntries.clear();

	std::wstring root = GetPluginDirectory();
	CreateDirectoryW(root.c_str(), nullptr);

	WIN32_FIND_DATAW folderData = {};
	HANDLE folderFind = FindFirstFileW((root + L"*").c_str(), &folderData);
	if (folderFind != INVALID_HANDLE_VALUE) {
		do {
			if (!(folderData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				continue;
			if (lstrcmpW(folderData.cFileName, L".") == 0 || lstrcmpW(folderData.cFileName, L"..") == 0)
				continue;

			std::wstring folder = root + folderData.cFileName + L"\\";
			WIN32_FIND_DATAW dllData = {};
			HANDLE dllFind = FindFirstFileW((folder + L"*.dll").c_str(), &dllData);
			if (dllFind != INVALID_HANDLE_VALUE) {
				do {
					if (dllData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
						continue;

				PluginEntry entry;
				entry.key = std::wstring(folderData.cFileName) + L"\\" + dllData.cFileName;
				entry.name = folderData.cFileName;
				entry.dllName = dllData.cFileName;
				// a newly dropped plugin starts disabled; the user enables it manually
				entry.enabled.value = false;
				entry.enabled.animT = 0.0f;
				for (const PluginEntry& previous : previousEntries) {
					if (_wcsicmp(previous.key.c_str(), entry.key.c_str()) == 0) {
						entry.enabled.value = previous.enabled.value;
						entry.enabled.animT = previous.enabled.value ? 1.0f : 0.0f;
						entry.options = previous.options;
						break;
					}
				}
				ConfigurePluginDefaults(entry);
				pluginEntries.push_back(entry);
				} while (FindNextFileW(dllFind, &dllData));

			FindClose(dllFind);
			}

			WIN32_FIND_DATAW luaData = {};
			HANDLE luaFind = FindFirstFileW((folder + L"*.lua").c_str(), &luaData);
			if (luaFind != INVALID_HANDLE_VALUE) {
				do {
					if (luaData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
						continue;

					PluginEntry luaEntry;
					luaEntry.key = std::wstring(folderData.cFileName) + L"\\" + luaData.cFileName;
					luaEntry.name = folderData.cFileName;
					luaEntry.dllName = luaData.cFileName;
					luaEntry.enabled.value = true;
					luaEntry.enabled.animT = 1.0f;
					for (const PluginEntry& previous : previousEntries) {
						if (_wcsicmp(previous.key.c_str(), luaEntry.key.c_str()) == 0) {
							luaEntry.enabled.value = previous.enabled.value;
							luaEntry.enabled.animT = previous.enabled.value ? 1.0f : 0.0f;
							luaEntry.options = previous.options;
							break;
						}
					}
					ConfigurePluginDefaults(luaEntry);
					pluginEntries.push_back(luaEntry);
				} while (FindNextFileW(luaFind, &luaData));

			FindClose(luaFind);
			}
		} while (FindNextFileW(folderFind, &folderData));

		FindClose(folderFind);
	}

	if (pluginEntries.empty()) {
		pluginListStatus = L"No native DLL plugins found";
	} else {
		pluginListStatus = std::to_wstring(pluginEntries.size()) + L" native DLL plugin(s)";
	}

	pluginListDirty = false;
}

void AetherApp::SendPluginSettings() {
	if (pluginListDirty)
		RefreshPluginList();

	if (!driver.isConnected)
		return;

	for (size_t i = 0; i < pluginEntries.size(); ++i) {
		SendPluginEnable(i);
	}
	for (size_t i = 0; i < pluginEntries.size(); ++i) {
		SendPluginOptions(i);
	}
}

void AetherApp::SendPluginEnable(size_t pluginIndex) {
	if (!driver.isConnected || pluginIndex >= pluginEntries.size())
		return;

	std::string key = WideToUtf8(pluginEntries[pluginIndex].key);
	driver.SendCommand("PluginEnable " + QuoteCommandArg(key) + " " + (pluginEntries[pluginIndex].enabled.value ? "on" : "off"));
}

void AetherApp::SendPluginOption(size_t pluginIndex, const PluginEntry::PluginOption& option) {
	if (!driver.isConnected || pluginIndex >= pluginEntries.size())
		return;

	std::string pluginKey = QuoteCommandArg(WideToUtf8(pluginEntries[pluginIndex].key));
	char cmd[256];
	if (option.kind == PluginEntry::PluginOption::ToggleOption) {
		sprintf_s(cmd, "PluginSet %s %s %d", pluginKey.c_str(), option.key.c_str(), option.toggle.value ? 1 : 0);
	}
	else {
		sprintf_s(cmd, "PluginSet %s %s %.9g", pluginKey.c_str(), option.key.c_str(), option.slider.value);
	}
	driver.SendCommand(cmd);
}

void AetherApp::SendPluginOptions(size_t pluginIndex) {
	if (!driver.isConnected || pluginIndex >= pluginEntries.size())
		return;

	for (const auto& option : pluginEntries[pluginIndex].options) {
		SendPluginOption(pluginIndex, option);
	}
}

void AetherApp::UpdatePluginCatalogInstallState() {
	for (auto& catalog : pluginCatalogEntries) {
		catalog.installed = false;
		catalog.needsUpdate = false;
		catalog.installedIdentity.clear();

		std::wstring catalogIdentity = catalog.name + L" " + Utf8ToWide(catalog.sourcePath);
		std::wstring catalogToken = NormalizePluginIdentity(catalog.name + L" " + Utf8ToWide(catalog.sourcePath));
		for (const auto& plugin : pluginEntries) {
			std::wstring pluginIdentity = plugin.key + L" " + plugin.name + L" " + plugin.dllName;
			if (CatalogNamesMatch(pluginIdentity, catalogIdentity)) {
				catalog.installed = true;
				catalog.installedIdentity = plugin.key;
				std::wstring pluginToken = NormalizePluginIdentity(plugin.name + L" " + plugin.dllName + L" " + plugin.key);
				catalog.needsUpdate = catalog.sourcePort && !catalogToken.empty() && !pluginToken.empty() && pluginToken != catalogToken;
				break;
			}
		}
		catalog.nativeAvailable = catalog.nativeAvailable || catalog.sourcePort || catalog.installed;
	}
}

void AetherApp::ClampPluginCatalogScroll() {
	if (pluginCatalogScrollY < 0.0f)
		pluginCatalogScrollY = 0.0f;

	float overlayH = Theme::Runtime::WindowHeight;
	float h = std::min(650.0f, overlayH - 54.0f);
	float listH = h - 148.0f;
	float visibleH = std::max(0.0f, listH - 52.0f);
	float contentH = (float)pluginCatalogEntries.size() * 30.0f + 8.0f;
	float maxScroll = contentH - visibleH;
	if (maxScroll < 0.0f)
		maxScroll = 0.0f;
	if (pluginCatalogScrollY > maxScroll)
		pluginCatalogScrollY = maxScroll;
}

bool AetherApp::RefreshPluginCatalog() {
	pluginCatalogEntries.clear();
	pluginCatalogStatus = L"Loading repository...";

	if (pluginListDirty)
		RefreshPluginList();

	std::wstring sourceOwner = GetSourceCatalogOwner(pluginRepoOwner);
	std::wstring sourceName = GetSourceCatalogName(pluginRepoOwner, pluginRepoName);
	std::wstring sourceRef = GetSourceCatalogRef(pluginRepoOwner, pluginRepoName, pluginRepoRef);
	std::wstring sourceTreePath =
		L"/repos/" + sourceOwner + L"/" + sourceName +
		L"/git/trees/" + sourceRef + L"?recursive=1";

	std::string sourceTreeJson;
	bool sourceTreeLoaded = HttpGetUtf8(L"api.github.com", sourceTreePath, sourceTreeJson);
	if (!sourceTreeLoaded) {
		driver.DebugLog("CATALOG", "tree fetch failed: owner=%S name=%S ref=%S body_len=%u",
			sourceOwner.c_str(), sourceName.c_str(), sourceRef.c_str(), (unsigned)sourceTreeJson.size());
	}
	if (!sourceTreeLoaded && pluginEntries.empty()) {
		pluginCatalogStatus = L"Failed to load GitHub repository tree (rate limit? try again in a minute)";
		return false;
	}

	// GitHub API paths are case-sensitive - accept Plugins/ and plugins/
	std::string sourcePrefix = "Plugins/"; // canonical casing
	std::vector<std::string> allPaths = sourceTreeLoaded ? JsonTreePaths(sourceTreeJson, false) : std::vector<std::string>();
	std::set<std::string> sourceFolders;
	auto startsWithCI = [](const std::string& s, const char* prefix) {
		size_t n = strlen(prefix);
		if (s.size() < n) return false;
		for (size_t i = 0; i < n; i++) {
			char a = s[i]; char b = prefix[i];
			if (a >= 'A' && a <= 'Z') a += 32;
			if (b >= 'A' && b <= 'Z') b += 32;
			if (a != b) return false;
		}
		return true;
	};
	for (const std::string& path : allPaths) {
		if (!startsWithCI(path, "Plugins/"))
			continue;
		// remember the actual casing from the repo (GitHub is case-sensitive)
		sourcePrefix = path.substr(0, 8); // "Plugins/" or "plugins/"
		size_t nextSlash = path.find('/', 8);
		if (nextSlash == std::string::npos || nextSlash == 8)
			continue;

		std::string topFolder = path.substr(8, nextSlash - 8);
		sourceFolders.insert(topFolder);

	}
	auto applySourceMetadata = [&](PluginCatalogEntry& entry) {
		const char* metadataNames[] = { "aether-plugin.json", "plugin.json", "metadata.json" };
		for (const char* metaName : metadataNames) {
			std::string metadataPath = entry.sourcePath + "/" + metaName;
			std::wstring rawPath = L"/" + sourceOwner + L"/" + sourceName + L"/" + sourceRef + L"/" + Utf8ToWide(metadataPath);
			std::string json;
			if (!HttpGetUtf8(L"raw.githubusercontent.com", rawPath, json))
				continue;

			std::wstring metaNameValue = Utf8ToWide(JsonStringValue(json, "Name"));
			std::wstring metaOwner = Utf8ToWide(JsonStringValue(json, "Owner"));
			std::wstring metaDescription = Utf8ToWide(JsonStringValue(json, "Description"));
			std::wstring metaVersion = Utf8ToWide(JsonStringValue(json, "PluginVersion"));
			std::wstring metaRepository = Utf8ToWide(JsonStringValue(json, "RepositoryUrl"));
			std::wstring metaWiki = Utf8ToWide(JsonStringValue(json, "WikiUrl"));
			std::wstring metaLicense = Utf8ToWide(JsonStringValue(json, "LicenseIdentifier"));
			if (!metaNameValue.empty()) entry.name = metaNameValue;
			if (!metaOwner.empty()) entry.owner = metaOwner;
			if (!metaDescription.empty()) entry.description = metaDescription;
			if (!metaVersion.empty()) entry.version = metaVersion;
			if (!metaRepository.empty()) entry.repositoryUrl = metaRepository;
			if (!metaWiki.empty()) entry.wikiUrl = metaWiki;
			if (!metaLicense.empty()) entry.license = metaLicense;
			break;
		}
	};

	int loaded = 0;
	for (const std::string& folder : sourceFolders) {
		PluginCatalogEntry entry;
		entry.name = Utf8ToWide(folder);
		entry.owner = sourceOwner;
		entry.description = L"Aether C++ filter source from Plugins.";
		entry.driverVersion = L"Aether";
		entry.sourcePath = sourcePrefix + folder;
		entry.sourcePort = true;
		entry.nativeAvailable = true;
		entry.repositoryUrl = L"https://github.com/" + sourceOwner + L"/" + sourceName + L"/tree/" + sourceRef + L"/" + Utf8ToWide(entry.sourcePath);
		applySourceMetadata(entry);
		pluginCatalogEntries.push_back(entry);
		loaded++;
	}

	for (const PluginEntry& plugin : pluginEntries) {
		bool alreadyListed = false;
		std::wstring pluginIdentity = plugin.key + L" " + plugin.name + L" " + plugin.dllName;
		for (const PluginCatalogEntry& entry : pluginCatalogEntries) {
			if (CatalogNamesMatch(pluginIdentity, entry.name + L" " + Utf8ToWide(entry.sourcePath))) {
				alreadyListed = true;
				break;
			}
		}
		if (alreadyListed)
			continue;

		PluginCatalogEntry local;
		local.name = plugin.name.empty() ? plugin.dllName : plugin.name;
		local.owner = L"Local";
		local.description = plugin.description.empty() ? L"Installed native Aether DLL filter." : plugin.description;
		local.version = L"Installed";
		local.driverVersion = L"Aether";
		local.downloadUrl = plugin.dllName;
		local.nativeAvailable = true;
		local.installed = true;
		pluginCatalogEntries.push_back(local);
	}

	UpdatePluginCatalogInstallState();
	if (pluginCatalogEntries.empty())
		pluginCatalogStatus = L"No Aether filters found in Plugins/ or local DLL plugins";
	else
		pluginCatalogStatus = std::to_wstring(pluginCatalogEntries.size()) + L" Aether filter(s)";

	if (selectedCatalogIndex >= (int)pluginCatalogEntries.size())
		selectedCatalogIndex = (int)pluginCatalogEntries.size() - 1;
	if (selectedCatalogIndex < 0)
		selectedCatalogIndex = 0;
	pluginCatalogAnimT = 0.0f;

	return !pluginCatalogEntries.empty();
}

bool AetherApp::DeleteInstalledPlugin(size_t index) {
	if (index >= pluginEntries.size())
		return false;

	bool restartService = driver.isConnected;
	if (restartService) {
		driver.SendCommand("PluginEnable " + QuoteCommandArg(WideToUtf8(pluginEntries[index].key)) + " off");
		driver.SendCommand("PluginReload");
		Sleep(100);
		driver.Stop();
		Sleep(250);
	}

	size_t slash = pluginEntries[index].key.find(L'\\');
	std::wstring folderName = slash == std::wstring::npos ? pluginEntries[index].name : pluginEntries[index].key.substr(0, slash);
	std::wstring folderPath = GetPluginDirectory() + folderName;
	bool ok = DeleteDirectoryTree(folderPath);
	RefreshPluginList();
	if (restartService) {
		StartDriverService();
	}
	if (driver.isConnected) {
		driver.SendCommand("PluginReload");
		SendPluginSettings();
		driver.SendCommand("PluginList");
	}
	UpdatePluginCatalogInstallState();
	return ok;
}

bool AetherApp::InstallLuaPluginWithDialog() {
	PrepareModalDialog();
	wchar_t filePath[MAX_PATH] = {};
	OPENFILENAMEW ofn = {};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = hWnd;
	ofn.lpstrFilter = L"Aether Lua Filter (*.lua)\0*.lua\0All Files (*.*)\0*.*\0";
	ofn.lpstrFile = filePath;
	ofn.nMaxFile = MAX_PATH;
	ofn.lpstrDefExt = L"lua";
	ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

	if (!GetOpenFileNameW(&ofn))
		return false;

	std::wstring pluginsRoot = GetPluginDirectory();
	wchar_t fileName[_MAX_FNAME] = {};
	wchar_t fileExt[_MAX_EXT] = {};
	_wsplitpath_s(filePath, nullptr, 0, nullptr, 0, fileName, _MAX_FNAME, fileExt, _MAX_EXT);
	std::wstring destDir = pluginsRoot + L"\\" + fileName;
	std::wstring destPath = destDir + L"\\" + fileName + fileExt;
	CreateDirectoryW(pluginsRoot.c_str(), nullptr);
	CreateDirectoryW(destDir.c_str(), nullptr);
	if (!CopyFileW(filePath, destPath.c_str(), FALSE))
		return false;

	if (!driver.isConnected)
		StartDriverService();

	if (driver.isConnected) {
		driver.SendCommand("PluginReload");
		driver.SendCommand("PluginList");
		Sleep(80);
		RefreshPluginList();
		SendPluginSettings();
		if (pluginManagerOpen)
			RefreshPluginCatalog();
		else
			UpdatePluginCatalogInstallState();
		return true;
	}

	return false;
}

bool AetherApp::InstallPluginWithDialog() {
	PrepareModalDialog();
	wchar_t filePath[MAX_PATH] = {};
	OPENFILENAMEW ofn = {};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = hWnd;
	ofn.lpstrFilter = L"Aether Native Plugin (*.dll)\0*.dll\0All Files (*.*)\0*.*\0";
	ofn.lpstrFile = filePath;
	ofn.nMaxFile = MAX_PATH;
	ofn.lpstrDefExt = L"dll";
	ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

	if (!GetOpenFileNameW(&ofn))
		return false;

	if (!driver.isConnected)
		StartDriverService();

	if (driver.isConnected) {
		std::string path = WideToUtf8(filePath);
		driver.SendCommand("PluginInstall \"" + path + "\"");
		driver.SendCommand("PluginList");
		Sleep(80);
		RefreshPluginList();
		SendPluginSettings();
		if (pluginManagerOpen)
			RefreshPluginCatalog();
		else
			UpdatePluginCatalogInstallState();
		return true;
	}

	RefreshPluginList();
	if (pluginManagerOpen)
		RefreshPluginCatalog();
	return false;
}

bool AetherApp::InstallPluginSourceWithDialog() {
	PrepareModalDialog();
	HRESULT initHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	bool shouldUninit = SUCCEEDED(initHr);

	IFileOpenDialog* dialog = nullptr;
	HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
	if (FAILED(hr)) {
		if (shouldUninit)
			CoUninitialize();
		pluginListStatus = L"Folder picker is not available";
		return false;
	}

	DWORD options = 0;
	dialog->GetOptions(&options);
	dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
	dialog->SetTitle(L"Select Aether plugin source folder");

	bool installed = false;
	if (SUCCEEDED(dialog->Show(hWnd))) {
		IShellItem* item = nullptr;
		if (SUCCEEDED(dialog->GetResult(&item))) {
			PWSTR folderPath = nullptr;
			if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &folderPath))) {
				std::wstring dllPath;
				std::wstring status;
				if (BuildAetherPluginSourceFolder(folderPath, dllPath, status)) {
					if (!driver.isConnected)
						StartDriverService();
					if (driver.isConnected) {
						driver.SendCommand("PluginInstall \"" + WideToUtf8(dllPath) + "\"");
						driver.SendCommand("PluginList");
						Sleep(100);
						RefreshPluginList();
						SendPluginSettings();
						if (pluginManagerOpen)
							RefreshPluginCatalog();
						else
							UpdatePluginCatalogInstallState();
						installed = true;
					}
					else {
						status = L"Build completed, but service is offline";
					}
				}
				pluginListStatus = status;
				pluginCatalogStatus = status;
				CoTaskMemFree(folderPath);
			}
			item->Release();
		}
	}

	dialog->Release();
	if (shouldUninit)
		CoUninitialize();
	return installed;
}

void AetherApp::OpenExternalUrl(const std::wstring& url) {
	if (url.empty()) {
		pluginCatalogStatus = L"No URL available";
		return;
	}

	HINSTANCE result = ShellExecuteW(hWnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	if ((INT_PTR)result <= 32)
		pluginCatalogStatus = L"Failed to open URL";
}

void AetherApp::ShowUpdateModal(const std::wstring& latestTag, const std::wstring& currentVersion, const std::wstring& releaseUrl) {
	updateLatestTag = latestTag;
	updateCurrentVersion = currentVersion;
	updateReleaseUrl = releaseUrl;
	updateModalOpen = true;
}

bool AetherApp::DownloadGitHubSourcePort(const PluginCatalogEntry& entry, std::wstring& folderPath, std::wstring& status) {
	if (entry.sourcePath.empty()) {
		status = L"Selected plugin has no source folder mapping";
		return false;
	}

	std::wstring repoOwner = GetSourceCatalogOwner(pluginRepoOwner);
	std::wstring repoName = GetSourceCatalogName(pluginRepoOwner, pluginRepoName);
	std::wstring repoRef = GetSourceCatalogRef(pluginRepoOwner, pluginRepoName, pluginRepoRef);
	std::wstring treePath = L"/repos/" + repoOwner + L"/" + repoName + L"/git/trees/" + repoRef + L"?recursive=1";

	std::string treeJson;
	if (!HttpGetUtf8(L"api.github.com", treePath, treeJson)) {
		status = L"Failed to read GitHub source tree";
		return false;
	}

	std::vector<std::string> paths = JsonTreePaths(treeJson, false);
	std::string prefix = entry.sourcePath + "/";
	std::wstring downloadRoot = GetPluginDirectory() + L"_sources\\" + SanitizePathSegment(entry.name) + L"\\";
	DeleteDirectoryTree(downloadRoot);
	std::error_code ec;
	std::filesystem::create_directories(downloadRoot, ec);
	if (ec) {
		status = L"Failed to create source download folder";
		return false;
	}

	int downloaded = 0;
	for (const std::string& path : paths) {
		if (path.find(prefix) != 0)
			continue;

		std::string relative = path.substr(prefix.size());
		if (relative.empty())
			continue;

		std::wstring rawPath = L"/" + repoOwner + L"/" + repoName + L"/" + repoRef + L"/" + Utf8ToWide(path);
		std::string body;
		if (!HttpGetUtf8(L"raw.githubusercontent.com", rawPath, body))
			continue;

		std::filesystem::path outputPath = std::filesystem::path(downloadRoot) / Utf8ToWide(relative);
		std::filesystem::create_directories(outputPath.parent_path(), ec);
		if (ec)
			continue;

		std::ofstream out(outputPath, std::ios::binary);
		if (!out.good())
			continue;
		out.write(body.data(), (std::streamsize)body.size());
		downloaded++;
	}

	if (downloaded == 0) {
		status = L"No source files were downloaded from the GitHub source folder";
		return false;
	}

	std::wstring prebuiltDll = FindBuiltAetherDll(downloadRoot);
	if (!prebuiltDll.empty() && DllHasAetherExports(prebuiltDll)) {
		folderPath = prebuiltDll;
		status = L"Downloaded prebuilt Aether DLL";
		return true;
	}

	folderPath = downloadRoot;
	status = L"Downloaded " + std::to_wstring(downloaded) + L" source file(s)";
	return true;
}

bool AetherApp::InstallRepositoryPlugin(PluginCatalogEntry& entry) {
	bool replacingInstalled = entry.installed;
	std::wstring replaceKey = entry.installedIdentity;

	if (entry.sourcePort) {
		std::wstring sourceFolder;
		std::wstring status;
		if (!DownloadGitHubSourcePort(entry, sourceFolder, status)) {
			pluginCatalogStatus = status;
			return false;
		}

		std::wstring dllPath;
		if (StringEndsWithNoCase(WideToUtf8(sourceFolder), ".dll")) {
			dllPath = sourceFolder;
			if (!DllHasAetherExports(dllPath)) {
				pluginCatalogStatus = L"Downloaded DLL is not an Aether native plugin";
				return false;
			}
		}
		else if (!BuildAetherPluginSourceFolder(sourceFolder, dllPath, status)) {
			pluginCatalogStatus = status;
			return false;
		}

		if (!driver.isConnected)
			StartDriverService();
		if (!driver.isConnected) {
			pluginCatalogStatus = L"Source port built, but service is offline";
			return false;
		}

		if (replacingInstalled && !replaceKey.empty())
			driver.SendCommand("PluginEnable " + QuoteCommandArg(WideToUtf8(replaceKey)) + " off");

		driver.SendCommand("PluginInstall \"" + WideToUtf8(dllPath) + "\"");
		driver.SendCommand("PluginReload");
		driver.SendCommand("PluginList");
		Sleep(120);
		RefreshPluginList();
		SendPluginSettings();
		UpdatePluginCatalogInstallState();
		pluginCatalogStatus = replacingInstalled ? L"Rebuilt and replaced installed source port" : L"Built and installed source port";
		entry.installed = true;
		entry.needsUpdate = false;
		return true;
	}

	pluginCatalogStatus = L"This entry is not installable automatically. Use Install DLL or Build Source.";
	return false;
}

void AetherApp::ClampScrollOffsets() {
	if (areaScrollY < 0) areaScrollY = 0;
	if (filterScrollY < 0) filterScrollY = 0;
	if (settingsScrollY < 0) settingsScrollY = 0;
	if (brushScrollY < 0) brushScrollY = 0;
	if (doctorScrollY < 0) doctorScrollY = 0;

	float visibleH = GetContentAreaBottom() - GetContentAreaTop();
	float maxScroll = areaContentH - visibleH;
	if (maxScroll < 0) maxScroll = 0;
	if (areaScrollY > maxScroll) areaScrollY = maxScroll;

	maxScroll = filterContentH - visibleH;
	if (maxScroll < 0) maxScroll = 0;
	if (filterScrollY > maxScroll) filterScrollY = maxScroll;

	maxScroll = settingsContentH - visibleH;
	if (maxScroll < 0) maxScroll = 0;
	if (settingsScrollY > maxScroll) settingsScrollY = maxScroll;

	maxScroll = brushContentH - visibleH;
	if (maxScroll < 0) maxScroll = 0;
	if (brushScrollY > maxScroll) brushScrollY = maxScroll;

	maxScroll = doctorContentH - visibleH;
	if (maxScroll < 0) maxScroll = 0;
	if (doctorScrollY > maxScroll) doctorScrollY = maxScroll;
}

static void RgbToHsv(float r, float g, float b, float& h, float& s, float& v) {
	float mx = fmaxf(fmaxf(r, g), b), mn = fminf(fminf(r, g), b), d = mx - mn;
	v = mx; s = mx > 0.0f ? d / mx : 0.0f; h = 0.0f;
	if (d > 0.00001f) {
		if (mx == r) h = (g - b) / d + (g < b ? 6.0f : 0.0f);
		else if (mx == g) h = (b - r) / d + 2.0f;
		else h = (r - g) / d + 4.0f;
		h /= 6.0f;
	}
}

static void HsvToRgb(float h, float s, float v, float& r, float& g, float& b) {
	int i = (int)(h * 6.0f);
	float f = h * 6.0f - i, p = v * (1.0f - s), q = v * (1.0f - f * s), t = v * (1.0f - (1.0f - f) * s);
	i %= 6;
	if (i == 0) { r = v; g = t; b = p; }
	else if (i == 1) { r = q; g = v; b = p; }
	else if (i == 2) { r = p; g = v; b = t; }
	else if (i == 3) { r = p; g = q; b = v; }
	else if (i == 4) { r = t; g = p; b = v; }
	else { r = v; g = p; b = q; }
}

void AetherApp::UpdateAccentAnimation() {
	if (perfMode) {
		// sync the base from whatever the config/theme loaded - never force the
		// stale default back over a freshly loaded accent (caused the blue reset)
		uiAccentBaseR = Theme::Custom::AccentR;
		uiAccentBaseG = Theme::Custom::AccentG;
		uiAccentBaseB = Theme::Custom::AccentB;
		accentPicker.SetRGB(uiAccentBaseR, uiAccentBaseG, uiAccentBaseB);
		return;
	}
	static float lastR = -1.0f, lastG = -1.0f, lastB = -1.0f;
	static int prevMode = 0;
	if (accentAnimMode == 0) {
		if (prevMode != 0) {
			Theme::Custom::SetAccent(uiAccentBaseR, uiAccentBaseG, uiAccentBaseB);
			accentPicker.SetRGB(uiAccentBaseR, uiAccentBaseG, uiAccentBaseB);
		}
		prevMode = 0;
		uiAccentBaseR = Theme::Custom::AccentR;
		uiAccentBaseG = Theme::Custom::AccentG;
		uiAccentBaseB = Theme::Custom::AccentB;
		lastR = uiAccentBaseR; lastG = uiAccentBaseG; lastB = uiAccentBaseB;
		return;
	}
	if (fabsf(Theme::Custom::AccentR - lastR) > 0.001f ||
		fabsf(Theme::Custom::AccentG - lastG) > 0.001f ||
		fabsf(Theme::Custom::AccentB - lastB) > 0.001f) {
		uiAccentBaseR = Theme::Custom::AccentR;
		uiAccentBaseG = Theme::Custom::AccentG;
		uiAccentBaseB = Theme::Custom::AccentB;
	}
	if (accentAnimMode == 1) {
		float f = 1.0f + 0.18f * sinf(accentAnimT * 2.4f);
		Theme::Custom::SetAccent(Clamp(uiAccentBaseR * f, 0.0f, 1.0f), Clamp(uiAccentBaseG * f, 0.0f, 1.0f), Clamp(uiAccentBaseB * f, 0.0f, 1.0f));
	}
	else {
		float h, s, v, r, g, b;
		RgbToHsv(uiAccentBaseR, uiAccentBaseG, uiAccentBaseB, h, s, v);
		// "Wave": gentle hue oscillation around the base color
		float range = 1.0f / 12.0f;
		h += sinf(accentAnimT * 0.8f) * range * 0.5f;
		if (h < 0.0f) h += 1.0f;
		if (h > 1.0f) h -= 1.0f;
		HsvToRgb(h, s, v, r, g, b);
		Theme::Custom::SetAccent(r, g, b);
	}
	lastR = Theme::Custom::AccentR; lastG = Theme::Custom::AccentG; lastB = Theme::Custom::AccentB;
	prevMode = accentAnimMode;
}

void AetherApp::ApplyPerfTweaks() {
	// disable scheduler priority boosts (focus events) while in performance mode
	SetProcessPriorityBoost(GetCurrentProcess(), perfMode ? TRUE : FALSE);
}

void AetherApp::ApplyAnimationSpeedMode() {
	if (perfMode) {
		Theme::Anim::SetAnimationScale(0.0f);
		return;
	}
	Theme::Anim::SetAnimationScale(animSpeedMode == 0 ? 1.0f : (animSpeedMode == 1 ? 0.35f : 0.0f));
}

void AetherApp::StartBgUrlDownload(const std::wstring& url) {
	if (bgUrlBusy.load())
		return;
	bgUrlLastUrl = url;
	bgUrlStatus = L"Downloading...";
	bgUrlStatusIsError = false;
	bgUrlBusy = true;
	bgUrlDone = false;
	bgUrlResultPath.clear();
	bgUrlResultError.clear();
	std::thread([this, url]() {
		std::wstring host, path, dest;
		std::string body;
		bool ok = false;
		bool hostOk = IsTrustedImageHost(url, host, path);
		if (hostOk && HttpGetUtf8(host.c_str(), path, body) && body.size() > 128) {
			bool png = body.size() > 4 && (unsigned char)body[0] == 0x89 && body[1] == 'P' && body[2] == 'N';
			bool jpg = body.size() > 3 && (unsigned char)body[0] == 0xFF && (unsigned char)body[1] == 0xD8;
			bool gif = body.size() > 6 && body[0] == 'G' && body[1] == 'I' && body[2] == 'F' && body[3] == '8';
			driver.DebugLog("BGURL", "magic: png=%d jpg=%d gif=%d size=%u first=%02X %02X %02X %02X",
				(int)png, (int)jpg, (int)gif, (unsigned)body.size(),
				(unsigned char)(body.size()>0?body[0]:0), (unsigned char)(body.size()>1?body[1]:0),
				(unsigned char)(body.size()>2?body[2]:0), (unsigned char)(body.size()>3?body[3]:0));
			if (png || jpg || gif) {
				// unique name per download: the RAM/disk caches key off the path,
				// reusing one name kept showing the previous image
				std::wstring bgsDir = GetConfigDirectory() + L"bgs";
				CreateDirectoryW(bgsDir.c_str(), nullptr);
				dest = bgsDir + L"\\sharedbg_" + std::to_wstring(GetTickCount()) + (png ? L".png" : gif ? L".gif" : L".jpg");
				WIN32_FIND_DATAW fd;
				HANDLE hf = FindFirstFileW((bgsDir + L"\\sharedbg_*").c_str(), &fd);
				if (hf != INVALID_HANDLE_VALUE) {
					do {
						if (bgsDir + L"\\" + fd.cFileName != dest)
							DeleteFileW((bgsDir + L"\\" + fd.cFileName).c_str());
					} while (FindNextFileW(hf, &fd));
					FindClose(hf);
				}
				std::ofstream f(dest, std::ios::binary);
				if (f.is_open()) {
					f.write(body.data(), (std::streamsize)body.size());
					ok = f.good();
				}
			}
		}
		if (ok) {
			bgUrlResultPath = dest;
		} else if (!hostOk) {
			bgUrlResultError = L"Host not allowed. Use a direct image link from i.imgur.com, i.ibb.co or cdn.discordapp.com (PNG/JPEG/GIF).";
		} else {
			bgUrlResultError = L"That is a page link, not an image. Right-click the picture in your browser, open it in a new tab and copy THAT address.";
		}
		bgUrlDone = true;
	}).detach();
}

// ===== presets embedded in the single user config =====

static std::vector<std::string> ReadPresetLines(const std::wstring& host, int n) {
	std::vector<std::string> out;
	std::string prefix = "Preset" + std::to_string(n) + ".";
	std::ifstream in(host);
	if (!in.is_open()) return out;
	std::string line;
	while (std::getline(in, line))
		if (line.rfind(prefix, 0) == 0)
			out.push_back(line.substr(prefix.size()));
	return out;
}

bool AetherApp::ConfigHasPreset(int n) {
	return !ReadPresetLines(GetConfigPath(), n).empty();
}

void AetherApp::SavePresetIntoConfig(int n) {
	std::wstring tmp = GetConfigDirectory() + L"_preset_swap.cfg";
	SaveConfig(tmp);
	std::string prefix = "Preset" + std::to_string(n) + ".";
	std::vector<std::string> body;
	{
		std::ifstream in(tmp);
		std::string line;
		while (std::getline(in, line)) {
			if (line.empty() || line[0] == '#') continue;
			if (line.rfind("Preset", 0) == 0) continue;
			body.push_back(prefix + line);
		}
	}
	DeleteFileW(tmp.c_str());
	std::wstring host = GetConfigPath();
	std::vector<std::string> kept;
	{
		std::ifstream in(host);
		std::string line;
		while (std::getline(in, line))
			if (line.rfind(prefix, 0) != 0)
				kept.push_back(line);
	}
	std::ofstream out(host);
	if (!out.is_open()) return;
	for (const std::string& line : kept)
		out << line << "\n";
	out << "\n";
	for (const std::string& line : body)
		out << line << "\n";
}

bool AetherApp::LoadPresetFromConfig(int n) {
	std::vector<std::string> body = ReadPresetLines(GetConfigPath(), n);
	if (body.empty()) return false;
	std::wstring tmp = GetConfigDirectory() + L"_preset_swap.cfg";
	{
		std::ofstream out(tmp);
		if (!out.is_open()) return false;
		out << "# preset load\n";
		for (const std::string& line : body)
			out << line << "\n";
	}
	loadingFromFile = true;
	LoadConfig(tmp);
	loadingFromFile = false;
	DeleteFileW(tmp.c_str());
	return true;
}

void AetherApp::MigrateLegacyPreset(int n) {
	// one-time import of the old standalone presetN.cfg into the user config
	std::wstring legacy = GetConfigDirectory() + L"preset" + std::to_wstring(n) + L".cfg";
	std::ifstream in(legacy);
	if (!in.is_open()) return;
	std::string prefix = "Preset" + std::to_string(n) + ".";
	std::wstring host = GetConfigPath();
	std::ofstream out(host, std::ios::app);
	if (!out.is_open()) return;
	out << "\n";
	std::string line;
	while (std::getline(in, line)) {
		if (line.empty() || line[0] == '#') continue;
		out << prefix << line << "\n";
	}
	DeleteFileW(legacy.c_str());
}

bool AetherApp::ChooseBackgroundImage() {
	PrepareModalDialog();
	wchar_t filePath[MAX_PATH] = {};
	OPENFILENAMEW ofn = {};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = hWnd;
	ofn.lpstrFilter = L"Image (*.png;*.jpg;*.jpeg;*.gif)\0*.png;*.jpg;*.jpeg;*.gif\0All Files (*.*)\0*.*\0";
	ofn.lpstrFile = filePath;
	ofn.nMaxFile = MAX_PATH;
	ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	if (!GetOpenFileNameW(&ofn))
		return false;
	if (bgImageBitmap) { bgImageBitmap->Release(); bgImageBitmap = nullptr; }
	bgLastPixels.clear(); bgLastPixels.shrink_to_fit(); bgLastW = bgLastH = 0;
	bgImagePath = filePath;
	bgImageLoaded = false;
	bgImageFailed = false;
	bgRetriedPath = false;
	bgImageErrorText[0] = 0;
	// keep a local copy next to the config so startup never waits on the original path
	if (!CopyFileW(filePath, GetBgCachePath().c_str(), FALSE))
		DeleteFileW(GetBgCachePath().c_str());
	AutoSaveConfig();
	return true;
}

bool AetherApp::NeedsFullFrameRate() const {
	if (perfMode) return driver.PenActiveNow();
	if (driver.PenActiveNow()) return true;
	// full DWM rate for ~0.9s after the last input; idle (accent anim and
	// particles included) renders at the user's Menu frame rate cap instead -
	// animations do not need the composition rate and must not bypass the cap
	return (std::chrono::steady_clock::now() - lastActivityTime) < std::chrono::milliseconds(900);
}

std::wstring AetherApp::GetBgCachePath() {
	return GetConfigDirectory() + L"bgcache.img";
}

// full image pipeline on the worker thread: file read + WIC decode + scale + convert to
// premultiplied BGRA. A 4K PNG decoded on the UI thread froze the window for seconds.
static bool DecodeImageToPixels(const std::wstring& path, std::vector<unsigned char>& outPx, UINT& outW, UINT& outH, UINT maxSize) {
	std::ifstream in(path, std::ios::binary);
	if (!in.is_open()) return false;
	in.seekg(0, std::ios::end);
	std::streamoff len = in.tellg();
	in.seekg(0, std::ios::beg);
	if (len <= 0 || len > 256 * 1024 * 1024) return false;
	std::vector<unsigned char> bytes((size_t)len);
	in.read((char*)bytes.data(), (std::streamsize)len);
	if (in.gcount() != (std::streamsize)len) return false;

	HRESULT cohr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	bool comHere = SUCCEEDED(cohr);
	IWICImagingFactory* f = nullptr;
	IWICBitmapDecoder* dec = nullptr;
	IWICBitmapFrameDecode* frame = nullptr;
	IWICBitmapScaler* scaler = nullptr;
	IWICFormatConverter* conv = nullptr;
	IStream* stream = nullptr;
	bool ok = false;
	do {
		HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)len);
		if (!mem) break;
		void* dst = GlobalLock(mem);
		if (!dst) { GlobalFree(mem); break; }
		memcpy(dst, bytes.data(), (size_t)len);
		GlobalUnlock(mem);
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) break;
		if (FAILED(CreateStreamOnHGlobal(mem, TRUE, &stream))) { GlobalFree(mem); break; }
		if (FAILED(f->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &dec))) break;
		if (FAILED(dec->GetFrame(0, &frame))) break;
		IWICBitmapSource* src = frame;
		UINT w = 0, h = 0;
		frame->GetSize(&w, &h);
		if (w == 0 || h == 0) break;
		if (maxSize > 0 && (w > maxSize || h > maxSize)) {
			UINT dw = maxSize, dh = maxSize;
			if (w > h) dh = (UINT)((float)maxSize * h / w);
			else if (h > w) dw = (UINT)((float)maxSize * w / h);
			if (FAILED(f->CreateBitmapScaler(&scaler))) break;
			if (FAILED(scaler->Initialize(frame, dw, dh, WICBitmapInterpolationModeHighQualityCubic))) break;
			src = scaler;
			w = dw; h = dh;
		}
		if (FAILED(f->CreateFormatConverter(&conv))) break;
		if (FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0f, WICBitmapPaletteTypeMedianCut))) break;
		UINT cw = 0, ch = 0;
		conv->GetSize(&cw, &ch);
		UINT stride = cw * 4;
		if (cw == 0 || ch == 0 || stride / 4 != cw) break;
		outPx.resize((size_t)stride * ch);
		WICRect rc = { 0, 0, (INT)cw, (INT)ch };
		if (FAILED(conv->CopyPixels(&rc, stride, (UINT)outPx.size(), outPx.data()))) { outPx.clear(); break; }
		outW = cw; outH = ch;
		ok = true;
	} while (false);
	if (conv) conv->Release();
	if (scaler) scaler->Release();
	if (frame) frame->Release();
	if (dec) dec->Release();
	if (stream) stream->Release();
	if (f) f->Release();
	if (comHere) CoUninitialize();
	return ok;
}

static bool DecodeGifFrames(const std::wstring& path, std::vector<AetherApp::GifFrame>& frames, UINT maxSize) {
	std::ifstream in(path, std::ios::binary);
	if (!in.is_open()) return false;
	in.seekg(0, std::ios::end);
	std::streamoff len = in.tellg();
	in.seekg(0, std::ios::beg);
	if (len <= 0 || len > 128 * 1024 * 1024) return false;
	std::vector<unsigned char> bytes((size_t)len);
	in.read((char*)bytes.data(), (std::streamoff)len);
	if (in.gcount() != (std::streamoff)len) return false;
	if (len < 6 || memcmp(bytes.data(), "GIF8", 4) != 0) return false;

	HRESULT cohr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	bool comHere = SUCCEEDED(cohr);
	IWICImagingFactory* f = nullptr;
	IWICBitmapDecoder* dec = nullptr;
	IStream* stream = nullptr;
	bool ok = false;
	do {
		HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)len);
		if (!mem) break;
		void* dst = GlobalLock(mem);
		if (!dst) { GlobalFree(mem); break; }
		memcpy(dst, bytes.data(), (size_t)len);
		GlobalUnlock(mem);
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) break;
		if (FAILED(CreateStreamOnHGlobal(mem, TRUE, &stream))) { GlobalFree(mem); break; }
		if (FAILED(f->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &dec))) break;
		UINT count = 0;
		if (FAILED(dec->GetFrameCount(&count)) || count == 0) break;
		if (count > 256) count = 256;
		OutputDebugStringA(("GIFDEC: frameCount=" + std::to_string(count)).c_str());
		for (UINT i = 0; i < count; i++) {
			IWICBitmapFrameDecode* frame = nullptr;
			IWICFormatConverter* conv = nullptr;
			IWICBitmapScaler* scaler = nullptr;
			if (FAILED(dec->GetFrame(i, &frame))) continue;
			UINT fw = 0, fh = 0;
			frame->GetSize(&fw, &fh);
			if (fw == 0 || fh == 0) { frame->Release(); continue; }
			IWICBitmapSource* src = frame;
			if (maxSize > 0 && (fw > maxSize || fh > maxSize)) {
				UINT dw = maxSize, dh = maxSize;
				if (fw > fh) dh = (UINT)((float)maxSize * fh / fw);
				else if (fh > fw) dw = (UINT)((float)maxSize * fw / fh);
				if (SUCCEEDED(f->CreateBitmapScaler(&scaler)) && SUCCEEDED(scaler->Initialize(frame, dw, dh, WICBitmapInterpolationModeFant))) {
					src = scaler; fw = dw; fh = dh;
				} else if (scaler) { scaler->Release(); scaler = nullptr; }
			}
			UINT delayMs = 100;
			IWICMetadataQueryReader* qr = nullptr;
			if (SUCCEEDED(frame->GetMetadataQueryReader(&qr)) && qr) {
				PROPVARIANT pv; PropVariantInit(&pv);
				if (SUCCEEDED(qr->GetMetadataByName(L"/grctlext/Delay", &pv)) && pv.vt == VT_UI2 && pv.uiVal > 0)
					delayMs = (UINT)pv.uiVal * 10;
				PropVariantClear(&pv);
				qr->Release();
			}
			if (SUCCEEDED(f->CreateFormatConverter(&conv)) && SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0f, WICBitmapPaletteTypeMedianCut))) {
				UINT cw = 0, ch = 0;
				conv->GetSize(&cw, &ch);
				if (cw && ch) {
					UINT stride = cw * 4;
					AetherApp::GifFrame gf;
					gf.px.resize((size_t)stride * ch);
					WICRect rc = { 0, 0, (INT)cw, (INT)ch };
					if (SUCCEEDED(conv->CopyPixels(&rc, stride, (UINT)gf.px.size(), gf.px.data()))) {
						gf.w = cw; gf.h = ch; gf.delayMs = delayMs;
						char dbg[96];
						snprintf(dbg, sizeof(dbg), "GIFDEC: frame %u %ux%u delay=%ums", i, cw, ch, delayMs);
						OutputDebugStringA(dbg);
						frames.push_back(std::move(gf));
					}
				}
			}
			if (conv) conv->Release();
			if (scaler) scaler->Release();
			frame->Release();
		}
		ok = !frames.empty();
	} while (false);
	if (dec) dec->Release();
	if (stream) stream->Release();
	if (f) f->Release();
	if (comHere) CoUninitialize();
	return ok;
}

void AetherApp::KickBgRead(const std::wstring& path) {
	if (bgReadThread.joinable()) return;
	bgReadWasCache = (_wcsicmp(path.c_str(), GetBgCachePath().c_str()) == 0);
	bgReadDone.store(false);
	bgReadOk = false;
	bgReadThread = std::thread([this, path]() {
		UINT wantMax = 4096;
		{
			std::ifstream probe(path.c_str(), std::ios::binary);
			char magic[6] = {};
			probe.read(magic, 6);
			if (probe && memcmp(magic, "GIF8", 4) == 0) {
				std::vector<GifFrame> gframes;
				if (DecodeGifFrames(path, gframes, wantMax)) {
					bgGifFramesBuf = std::move(gframes);
					bgIsGif = true;
					bgReadOk = true;
					bgReadDone.store(true);
					return;
				}
			}
		}
		bgIsGif = false;
		bgGifFramesBuf.clear();
		std::vector<unsigned char> px;
		UINT w = 0, h = 0;
		if (DecodeImageToPixels(path, px, w, h, wantMax)) {
			bgPixels = std::move(px);
			bgPixelW = w; bgPixelH = h;
			bgReadOk = true;
		}
		bgReadDone.store(true);
	});
}

void AetherApp::DrawSegmentedRow(const wchar_t* const* names, int count, int* value, float x, float y, float w) {
	float bw = (w - (count - 1) * 4.0f) / (float)count;
	for (int i = 0; i < count; i++) {
		float bx = x + i * (bw + 4.0f);
		bool active = (i == *value);
		bool hov = PointInRect(mouseX, mouseY, bx, y, bw, 26.0f);
		if (active) {
			renderer.FillRoundedRect(bx, y, bw, 26.0f, 6, Theme::AccentPrimary());
			renderer.DrawText(names[i], bx, y, bw, 26.0f, D2D1::ColorF(0xFFFFFF), renderer.pFontSmall, Renderer::AlignCenter);
		} else {
			renderer.FillRoundedRect(bx, y, bw, 26.0f, 6, hov ? Theme::BgHover() : Theme::BgElevated());
			renderer.DrawRoundedRect(bx, y, bw, 26.0f, 6, Theme::BorderSubtle());
			renderer.DrawText(names[i], bx, y, bw, 26.0f, hov ? Theme::TextPrimary() : Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignCenter);
		}
		if (hov && mouseClicked)
			*value = i;
	}
}

void AetherApp::DrawBackground() {
	float w = Theme::Runtime::WindowWidth;
	float h = Theme::Runtime::WindowHeight;

	D2D1_COLOR_F contentBg = LerpColor(Theme::BgDeep(), Theme::BgBase(), 0.85f);
	renderer.FillRect(0, 0, w, h, contentBg);

	bgAnimT += deltaTime;

	D2D1_COLOR_F dot = Theme::BorderNormal();
	dot.a = 0.04f;
	float startX = Theme::Size::SidebarWidth + 20.0f;
	float startY = Theme::Size::HeaderHeight + 18.0f;
	for (float gy = startY; gy < h - 36.0f; gy += 28.0f) {
		for (float gx = startX; gx < w - 12.0f; gx += 28.0f) {
			renderer.FillCircle(gx, gy, 0.6f, dot);
		}
	}

	if (particleStyle == 3 || perfMode) return;

	if (particleStyle == 0) {
		if (!twinkleStarsInitialized) {
			float minX = Theme::Size::SidebarWidth + 18.0f;
			float minY = Theme::Size::HeaderHeight + 14.0f;
			float spanX = std::max(1.0f, w - minX - 18.0f);
			float spanY = std::max(1.0f, h - minY - 38.0f);
			for (int i = 0; i < MAX_TWINKLE_STARS; i++) {
				TwinkleStar& ts = twinkleStars[i];
				ts.x = minX + (float)(rand() % (int)spanX);
				ts.y = minY + (float)(rand() % (int)spanY);
				ts.phase = (rand() % 628) / 100.0f;
				ts.speed = 0.7f + (rand() % 140) / 100.0f;
				ts.size = 0.55f + (rand() % 120) / 100.0f;
				ts.alpha = 0.09f + (rand() % 18) / 100.0f;
			}
			twinkleStarsInitialized = true;
		}

		for (int i = 0; i < MAX_TWINKLE_STARS; i++) {
			TwinkleStar& ts = twinkleStars[i];
			float pulse = sinf(bgAnimT * ts.speed + ts.phase) * 0.5f + 0.5f;
			float alpha = ts.alpha * (0.35f + pulse * 0.85f);
			D2D1_COLOR_F starCol = LerpColor(Theme::TextMuted(), Theme::AccentPrimary(), pulse * 0.35f);
			starCol.a = alpha;
			renderer.FillCircle(ts.x, ts.y, ts.size, starCol);
			if (ts.size > 1.2f && pulse > 0.68f) {
				D2D1_COLOR_F rayCol = starCol;
				rayCol.a = alpha * 0.55f;
				float ray = ts.size * (2.2f + pulse);
				renderer.DrawLine(ts.x - ray, ts.y, ts.x + ray, ts.y, rayCol, 0.7f);
				renderer.DrawLine(ts.x, ts.y - ray, ts.x, ts.y + ray, rayCol, 0.7f);
			}
		}

		starSpawnTimer -= deltaTime;
		if (starSpawnTimer <= 0.0f) {
			for (int i = 0; i < MAX_STARS; i++) {
				if (!stars[i].active) {
					ShootingStar& s = stars[i];
					s.active = true;
					bool fromTop = (rand() % 3) != 0;
					if (fromTop) {
						s.x = w * 0.1f + (rand() % (int)(w * 0.9f));
						s.y = -10.0f;
					} else {
						s.x = w + 10.0f;
						s.y = (float)(rand() % (int)(h * 0.4f));
					}
					float angle = 2.7f + (rand() % 80) / 100.0f;
					float speed = 100.0f + (float)(rand() % 220);
					s.vx = cosf(angle) * speed;
					s.vy = sinf(angle) * speed;
					s.maxLife = 1.8f + (rand() % 250) / 100.0f;
					s.life = s.maxLife;
					s.tailLen = 35.0f + (rand() % 60);
					s.brightness = 0.12f + (rand() % 16) / 100.0f;
					break;
				}
			}
			starSpawnTimer = 1.2f + (rand() % 220) / 100.0f;
		}

		for (int i = 0; i < MAX_STARS; i++) {
			ShootingStar& s = stars[i];
			if (!s.active) continue;

			s.x += s.vx * deltaTime;
			s.y += s.vy * deltaTime;
			s.life -= deltaTime;

			if (s.life <= 0 || s.x < -100 || s.x > w + 100 || s.y > h + 100) {
				s.active = false;
				continue;
			}

			float lifeT = s.life / s.maxLife;
			float fade = (lifeT > 0.85f) ? (1.0f - lifeT) / 0.15f : (lifeT < 0.25f) ? lifeT / 0.25f : 1.0f;
			float alpha = s.brightness * fade;

			float speed = sqrtf(s.vx * s.vx + s.vy * s.vy);
			float nx = (speed > 0.1f) ? s.vx / speed : 0;
			float ny = (speed > 0.1f) ? s.vy / speed : 0;

			D2D1_COLOR_F glowCol = Theme::AccentPrimary();
			glowCol.a = alpha * 0.3f;
			renderer.FillCircle(s.x, s.y, 4.0f, glowCol);

			int segments = 8;
			for (int seg = 0; seg < segments; seg++) {
				float t = (float)seg / (float)segments;
				float tx = s.x - nx * s.tailLen * t;
				float ty = s.y - ny * s.tailLen * t;
				float segAlpha = alpha * (1.0f - t * 0.9f);
				float segR = 1.4f * (1.0f - t * 0.7f);
				D2D1_COLOR_F starCol = LerpColor(Theme::AccentPrimary(), Theme::AccentSecondary(), t);
				starCol.a = segAlpha;
				renderer.FillCircle(tx, ty, segR, starCol);
			}

			D2D1_COLOR_F headCol = D2D1::ColorF(0xFFFFFF, alpha * 1.8f);
			renderer.FillCircle(s.x, s.y, 1.6f, headCol);
		}
	}

	else if (particleStyle == 1) {
		if (!firefliesInitialized) {
			for (int i = 0; i < MAX_FIREFLIES; i++) {
				Firefly& f = fireflies[i];
				f.active = true;
				f.baseX = Theme::Size::SidebarWidth + 30.0f + (float)(rand() % (int)(w - Theme::Size::SidebarWidth - 60));
				f.baseY = Theme::Size::HeaderHeight + 20.0f + (float)(rand() % (int)(h - Theme::Size::HeaderHeight - 80));
				f.x = f.baseX;
				f.y = f.baseY;
				f.phase = (rand() % 1000) / 100.0f;
				f.speed = 0.3f + (rand() % 100) / 100.0f;
				f.radius = 1.5f + (rand() % 20) / 10.0f;
				f.alpha = 0.0f;
				f.wanderAngle = (rand() % 628) / 100.0f;
			}
			firefliesInitialized = true;
		}

		for (int i = 0; i < MAX_FIREFLIES; i++) {
			Firefly& f = fireflies[i];
			if (!f.active) continue;

			f.phase += deltaTime * f.speed;
			f.wanderAngle += (((rand() % 100) - 50) / 500.0f) * deltaTime * 60.0f;

			f.x += cosf(f.wanderAngle) * 12.0f * deltaTime;
			f.y += sinf(f.wanderAngle) * 8.0f * deltaTime;

			float dx = f.baseX - f.x;
			float dy = f.baseY - f.y;
			f.x += dx * 0.3f * deltaTime;
			f.y += dy * 0.3f * deltaTime;

			float pulse = (sinf(f.phase * 1.5f) * 0.5f + 0.5f);
			float targetAlpha = pulse * 0.24f + 0.05f;
			f.alpha = Lerp(f.alpha, targetAlpha, deltaTime * 2.0f);

			D2D1_COLOR_F glowOuter = Theme::AccentPrimary();
			glowOuter.a = f.alpha * 0.3f;
			renderer.FillCircle(f.x, f.y, f.radius * 3.0f, glowOuter);

			D2D1_COLOR_F glowInner = Theme::AccentSecondary();
			glowInner.a = f.alpha * 0.7f;
			renderer.FillCircle(f.x, f.y, f.radius * 1.5f, glowInner);

			D2D1_COLOR_F core = D2D1::ColorF(0xFFFFFF, f.alpha * 1.2f);
			renderer.FillCircle(f.x, f.y, f.radius * 0.5f, core);
		}
	}

	else if (particleStyle == 2) {
		// "Dust": faint motes drifting slowly, like dust in a light beam
		if (!snowInitialized) {
			for (int i = 0; i < MAX_SNOWFLAKES; i++) {
				Snowflake& s = snowflakes[i];
				s.active = true;
				s.x = Theme::Size::SidebarWidth + (float)(rand() % (int)(w - Theme::Size::SidebarWidth));
				s.y = (float)(rand() % (int)h);
				s.speed = 2.0f + (rand() % 60) / 10.0f;
				s.drift = ((rand() % 100) - 50) / 50.0f * 3.0f;
				s.size = 0.8f + (rand() % 16) / 10.0f;
				s.alpha = 0.13f + (rand() % 14) / 100.0f;
				s.wobblePhase = (rand() % 628) / 100.0f;
			}
			snowInitialized = true;
		}

		for (int i = 0; i < MAX_SNOWFLAKES; i++) {
			Snowflake& s = snowflakes[i];
			if (!s.active) continue;

			s.wobblePhase += deltaTime * 0.6f;
			s.y += (s.speed - 3.0f) * deltaTime;
			s.x += (s.drift + sinf(s.wobblePhase) * 2.0f) * deltaTime;

			if (s.y < -6) s.y = h + 5;
			if (s.y > h + 6) s.y = -5;
			if (s.x < Theme::Size::SidebarWidth - 5) s.x = w;
			if (s.x > w + 5) s.x = Theme::Size::SidebarWidth;

			float tw = 0.45f + 0.55f * sinf(s.wobblePhase * 1.7f);
			D2D1_COLOR_F core = LerpColor(Theme::TextMuted(), Theme::AccentPrimary(), 0.30f);
			core.a = s.alpha * tw;
			renderer.FillCircle(s.x, s.y, s.size, core);
		}
	}
}

void AetherApp::DrawLogoBadge(float x, float y) {
	if (renderer.pLogoBitmap) {

		D2D1_COLOR_F tint = Theme::AccentPrimary();

		tint.r = tint.r * 0.6f + Theme::Base::TextPriR * 0.4f;
		tint.g = tint.g * 0.6f + Theme::Base::TextPriG * 0.4f;
		tint.b = tint.b * 0.6f + Theme::Base::TextPriB * 0.4f;
		tint.a = 1.0f;
		renderer.DrawBitmapTinted(renderer.pLogoBitmap, x - 1.0f, y - 3.0f, 38.0f, 38.0f, tint, 1.0f);
		return;
	}

	D2D1_COLOR_F glyphCol = Theme::AccentPrimary();
	glyphCol.r = glyphCol.r * 0.6f + Theme::Base::TextPriR * 0.4f;
	glyphCol.g = glyphCol.g * 0.6f + Theme::Base::TextPriG * 0.4f;
	glyphCol.b = glyphCol.b * 0.6f + Theme::Base::TextPriB * 0.4f;
	renderer.DrawText(L"\x2726", x, y, 32.0f, 32.0f, glyphCol, renderer.pFontTitle, Renderer::AlignCenter);
}

void AetherApp::DrawHeader() {
	float w = Theme::Runtime::WindowWidth;
	float h = Theme::Size::HeaderHeight;
	renderer.FillRect(0, 0, w, h, Theme::BgSurface());
	renderer.DrawLine(0, h, w, h, Theme::BorderSubtle());

	
	float titleX = Theme::Size::SidebarWidth + 16;
	DrawLogoBadge(titleX, 10);
	renderer.DrawText(L"AETHER", titleX + 44, -1, 170, h, Theme::TextPrimary(), renderer.pFontTitle);

	
	if (w > 480.0f) {
		float badgeW = 62.0f;
		float badgeH = 22.0f;
		renderer.FillRoundedRect(titleX + 129, 13, badgeW, badgeH, 4, Theme::BgElevated());
		renderer.DrawRoundedRect(titleX + 129, 13, badgeW, badgeH, 4, Theme::BorderSubtle(), 1.0f);
		renderer.DrawText(AETHERGUI_VERSION_W, titleX + 129, 13, badgeW, badgeH,
			Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignCenter);
	}

	
	if (w > 640.0f && sidebar.activeIndex >= 0 && sidebar.activeIndex < (int)sidebar.tabs.size()) {
		renderer.DrawText(sidebar.tabs[sidebar.activeIndex].label, titleX + 196.0f, 0, 160, h,
			Theme::TextMuted(), renderer.pFontSmall);
	}

	
	float stopW = 72.0f;
	float stopX = w - stopW - 14.0f;
	startStopBtn.x = stopX;
	startStopBtn.y = 9;
	startStopBtn.width = stopW;
	startStopBtn.label = driver.isConnected ? L"Stop" : L"Retry";
	startStopBtn.isPrimary = !driver.isConnected;

	
	float startupW = 96.0f;
	float startupX = stopX - startupW - 10.0f;
	if (startupX > titleX + 220.0f && w > 660.0f) {
		autoStartBtn.x = startupX;
		autoStartBtn.y = 11;
		autoStartBtn.width = startupW;
		autoStartBtn.height = 26;
		autoStartBtn.isPrimary = false;
		autoStartBtn.label = autoStartEnabled ? L"Startup on" : L"Startup off";
		autoStartBtn.tooltip = L"Start AetherGUI when Windows starts";
		bool clicked = autoStartBtn.Update(mouseX, mouseY, mouseClicked, deltaTime);
		autoStartBtn.Draw(renderer);
		if (clicked) toggleAutoStart();
	}

	
	float pillW = 96.0f;
	float pillX = startupX - pillW - 10.0f;
	if (pillX > titleX + 220.0f) {
		bool tabletOk = driver.isConnected && driver.tabletConnected.load();
		D2D1_COLOR_F pillBg = tabletOk ? Theme::AccentDim() : Theme::BgElevated();
		D2D1_COLOR_F pillTxt = tabletOk ? Theme::Success() : Theme::TextSecondary();
		D2D1_COLOR_F pillBorder = tabletOk ? Theme::BorderAccent() : Theme::BorderSubtle();
		renderer.FillRoundedRect(pillX, 11, pillW, 26, 13, pillBg);
		renderer.DrawRoundedRect(pillX, 11, pillW, 26, 13, pillBorder, 1.0f);
		renderer.DrawText(tabletOk ? L"Connected" : (driver.isConnected ? L"No Tablet" : L"Starting"),
			pillX, 11, pillW, 26, pillTxt, renderer.pFontSmall, Renderer::AlignCenter);
	}

	
	float chipW = 148.0f;
	float chipX = pillX - chipW - 10.0f;
	if (w > 840.0f && !displayTargets.empty() && chipX > titleX + 220.0f) {
		std::wstring label = Ellipsize(displayTargets[selectedDisplayTarget].label, 18);
		
		float iconW = 18.0f;
		float textW = 90.0f;
		float gap = 4.0f;
		float totalW = iconW + gap + textW;
		float contentX = chipX + (chipW - totalW) * 0.5f;
		renderer.FillRoundedRect(chipX, 11, chipW, 26, 13, Theme::BgElevated());
		renderer.DrawRoundedRect(chipX, 11, chipW, 26, 13, Theme::BorderSubtle(), 1.0f);
		renderer.DrawText(L"\xE7F4", contentX, 11, iconW, 26,
			Theme::AccentPrimary(), renderer.pFontIcon, Renderer::AlignCenter);
		renderer.DrawText(label.c_str(), contentX + iconW + gap, 11, textW, 26,
			Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignLeft);
	}

	if (startStopBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		if (driver.isConnected) {
			autoStartEnabled = false;
			autoStartRetryCount = 0;
			driver.Stop();
		} else {
			autoStartRetryTimer = 0.0f;
			StartDriverService();
		}
	}
	startStopBtn.Draw(renderer);
}

void AetherApp::DrawOverclockInfo(float x, float y, float w) {
	float h = 88.0f;
	float hz = Clamp(overclockHz.value, 100.0f, 2000.0f);
	float intervalMs = 1000.0f / hz;
	float norm = (hz - 100.0f) / (2000.0f - 100.0f);
	norm = Clamp(norm, 0.0f, 1.0f);

	renderer.FillRoundedRect(x, y, w, h, 6, Theme::BgElevated());
	renderer.DrawRoundedRect(x, y, w, h, 6, Theme::BorderSubtle());

	float actualHz = driver.penHz.load();
	float latAvg  = driver.latencyAvgMs.load();
	float latP99  = driver.latencyP99Ms.load();
	float latMax  = driver.latencyMaxMs.load();
	int   latN    = driver.latencySamples.load();

	wchar_t line1[96];
	wchar_t line2[96];
	swprintf_s(line1, L"%s target: %.0f Hz   |   Actual: %.0f Hz",
		overclockEnabled.value ? L"Enabled" : L"Disabled",
		hz, actualHz);
	swprintf_s(line2, L"Timer %.2f ms   USB/tablet polling can still cap actual rate",
		intervalMs);

	renderer.DrawText(line1, x + 12, y + 8, w - 24, 16,
		overclockEnabled.value ? Theme::AccentPrimary() : Theme::TextMuted(), renderer.pFontSmall);
	renderer.DrawText(line2, x + 12, y + 34, w - 24, 18, Theme::TextMuted(), renderer.pFontSmall);

	float meterX = x + 12;
	float meterY = y + 27;
	float meterW = w - 24;
	float meterH = 4;
	renderer.FillRoundedRect(meterX, meterY, meterW, meterH, 2, Theme::BgElevated());
	if (norm > 0.01f) {
		renderer.FillRoundedRect(meterX, meterY, meterW * norm, meterH, 2, Theme::AccentPrimary());
		renderer.FillRectGradientH(meterX, meterY, meterW * norm, meterH, Theme::AccentPrimary(), Theme::AccentSecondary());
	}

	wchar_t latLine[160];
	if (latN > 0) {
		swprintf_s(latLine,
			L"Internal latency  average %.2f ms   usually below %.2f ms   worst spike %.2f ms   over %d samples",
			latAvg, latP99, latMax, latN);
	}
	else {
		wcscpy_s(latLine, L"Internal latency  measuring\u2026");
	}
	renderer.DrawText(latLine, x + 12, y + 60, w - 24, 18,
		Theme::TextSecondary(), renderer.pFontSmall);
}

void AetherApp::DrawAreaPanel() {
	float cx = Theme::Size::SidebarWidth + Theme::Size::Padding;
	float cw = std::max(220.0f, Theme::Runtime::WindowWidth - Theme::Size::SidebarWidth - Theme::Size::Padding * 2);
	bool areaSingleColumn = cw < 520.0f;
	float hw = areaSingleColumn ? cw : (cw - Theme::Size::Padding) * 0.5f;
	float yStart = Theme::Size::HeaderHeight + Theme::Size::Padding;
	float y = yStart - areaScrollY;
	float visibleContentH = std::max(360.0f, GetContentAreaBottom() - yStart - Theme::Size::Padding);

	SectionHeader sec;
	auto drawValueControl = [&](Slider& control, float px, float py, float pw) -> bool {
		control.x = px;
		control.y = py;
		control.width = pw;
		if (area.customValues.value) {
			bool changed = control.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime);
			control.Draw(renderer);
			return changed;
		}
		bool changed = control.UpdateInput(mouseX, mouseY, mouseDown, mouseClicked, deltaTime);
		control.DrawInput(renderer);
		return changed;
	};
	auto drawInputControl = [&](Slider& control, float px, float py, float pw) -> bool {
		control.x = px;
		control.y = py;
		control.width = pw;
		bool changed = control.UpdateInput(mouseX, mouseY, mouseDown, mouseClicked, deltaTime);
		control.DrawInput(renderer);
		return changed;
	};
	float valueControlStep = area.customValues.value ? 42.0f : 48.0f;

	sec.Layout(cx, y, cw, L"SCREEN MAP");
	wchar_t resBuf[64];
	swprintf_s(resBuf, L"Desktop: %.0fx%.0f", detectedScreenW, detectedScreenH);
	renderer.DrawText(resBuf, cx + cw - 180, y, 180, 18, Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignRight);
	y += sec.Draw(renderer);

	{
		float selectorH = 30.0f;
		float labelX = cx + 42.0f;
		float labelW = std::max(120.0f, cw - 132.0f);

		displayPrevBtn.Layout(cx, y, 32, 28, L"<", false);
		if (displayPrevBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			ApplyDisplayTarget(selectedDisplayTarget - 1);
		}
		displayPrevBtn.Draw(renderer);

		renderer.FillRoundedRect(labelX, y, labelW, 28, 6, Theme::BgElevated());
		renderer.DrawRoundedRect(labelX, y, labelW, 28, 6, Theme::BorderSubtle());

		const wchar_t* targetLabel = L"Full desktop";
		if (selectedDisplayTarget >= 0 && selectedDisplayTarget < (int)displayTargets.size())
			targetLabel = displayTargets[selectedDisplayTarget].label.c_str();
		renderer.DrawText(L"\xE7F4", labelX + 8, y, 28, 28, Theme::BrandHot(), renderer.pFontIcon, Renderer::AlignCenter);
		renderer.DrawText(targetLabel, labelX + 36, y, labelW - 44, 28, Theme::TextPrimary(), renderer.pFontSmall, Renderer::AlignLeft);

		displayNextBtn.Layout(labelX + labelW + 8, y, 32, 28, L">", false);
		if (displayNextBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			ApplyDisplayTarget(selectedDisplayTarget + 1);
		}
		displayNextBtn.Draw(renderer);

		y += selectorH + 8.0f;
	}

	float toggleRowY = y;
	area.customValues.x = cx;
	area.customValues.y = toggleRowY;
	bool customValuesChanged = area.customValues.Update(mouseX, mouseY, mouseClicked, deltaTime);
	if (customValuesChanged) {
		if (!area.customValues.value) {
			CenterScreenArea();
			ApplyAllSettings();
		}
		AutoSaveConfig();
	}
	area.customValues.Draw(renderer);

	if (areaSingleColumn) {
		y += 32.0f;
		area.autoCenter.x = cx;
		area.autoCenter.y = y;
	}
	else {
		area.autoCenter.x = cx + 190.0f;
		area.autoCenter.y = toggleRowY;
	}
	if (area.autoCenter.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		if (area.autoCenter.value) {
			CenterScreenArea();
			ApplyAllSettings();
		}
		AutoSaveConfig();
	}
	area.autoCenter.Draw(renderer);

	valueControlStep = area.customValues.value ? 42.0f : 48.0f;
	y += 36.0f;

	{
		float previewMaxW = areaSingleColumn ? (cw - 8) : (hw - 20);
		float screenAspect = std::max(0.1f, detectedScreenW / std::max(1.0f, detectedScreenH));
		float previewW = previewMaxW;
		float previewH = previewW / screenAspect;
		if (!areaSingleColumn) {
			float previewMaxH = Clamp(visibleContentH * 0.34f, 240.0f, 340.0f);
			if (previewH > previewMaxH) {
				previewH = previewMaxH;
				previewW = previewH * screenAspect;
			}
		}
		float previewX = areaSingleColumn ? cx : cx + (previewMaxW - previewW) * 0.5f;
		float previewY = y;

		renderer.FillRoundedRect(previewX, previewY, previewW, previewH, 6, Theme::BgElevated());
		renderer.DrawRoundedRect(previewX, previewY, previewW, previewH, 6, Theme::BorderSubtle());

		float totalScreenW = detectedScreenW;
		float scaleX = previewW / totalScreenW;
		float scaleY = previewH / detectedScreenH;
		float scale = (scaleX < scaleY) ? scaleX : scaleY;

		float mappedX = previewX + area.screenX.value * scale;
		float mappedY = previewY + area.screenY.value * scale;
		float mappedW = area.screenWidth.value * scale;
		float mappedH = area.screenHeight.value * scale;

		if (mappedW > previewW) mappedW = previewW;
		if (mappedH > previewH) mappedH = previewH;

		bool hoveringScreenMap = PointInRect(mouseX, mouseY, mappedX, mappedY, mappedW, mappedH);
		if (hoveringScreenMap && mouseClicked && !isDraggingArea) {
			PushUndoCheckpoint();
			isDraggingArea = true;
			dragTarget = 1;
			dragStartMouseX = mouseX;
			dragStartMouseY = mouseY;
			dragStartValX = area.screenX.value;
			dragStartValY = area.screenY.value;
			dragScale = 1.0f / scale;
		}
		if (isDraggingArea && dragTarget == 1) {
			float dx = (mouseX - dragStartMouseX) * dragScale;
			float dy = (mouseY - dragStartMouseY) * dragScale;
			area.screenX.value = dragStartValX + dx;
			area.screenY.value = dragStartValY + dy;
			ClampScreenArea();
		}

		float zoneAlpha = (hoveringScreenMap || (isDraggingArea && dragTarget == 1)) ? 0.34f : 0.22f;
		D2D1_COLOR_F screenHot = Theme::BrandHot();
		D2D1_COLOR_F screenCold = Theme::AccentPrimary();
		screenHot.a = zoneAlpha;
		screenCold.a = zoneAlpha;
		renderer.FillRoundedRect(mappedX, mappedY, mappedW, mappedH, 2, Theme::AccentDim());
		renderer.FillRectGradientH(mappedX, mappedY, mappedW, mappedH, screenHot, screenCold);
		renderer.DrawRoundedRect(mappedX, mappedY, mappedW, mappedH, 2, Theme::BrandHot(), 1.2f);
		renderer.DrawRoundedRect(mappedX + 1, mappedY + 1, mappedW - 2, mappedH - 2, 2, Theme::BorderAccent(), 0.9f);

		if (driver.isConnected && driver.penActive.load()) {
			float px = driver.penX.load();
			float py = driver.penY.load();

			float tx = 0.0f, ty = 0.0f;
			if (area.tabletWidth.value > 0.1f && area.tabletHeight.value > 0.1f) {
				DriverBridge::TabletInfo ti = driver.GetTabletInfo();
				float fullW = (ti.width > 1.0f) ? ti.width : 152.0f;
				float fullH = (ti.height > 1.0f) ? ti.height : 95.0f;
				float effX = (area.tabletX.value > 0.01f) ? area.tabletX.value : fullW * 0.5f;
				float effY = (area.tabletY.value > 0.01f) ? area.tabletY.value : fullH * 0.5f;
				tx = (px - (effX - area.tabletWidth.value * 0.5f)) / area.tabletWidth.value;
				ty = (py - (effY - area.tabletHeight.value * 0.5f)) / area.tabletHeight.value;
				tx = Clamp(tx, 0.0f, 1.0f);
				ty = Clamp(ty, 0.0f, 1.0f);
			}
			float dotX = previewX + (area.screenX.value + tx * area.screenWidth.value) * scale;
			float dotY = previewY + (area.screenY.value + ty * area.screenHeight.value) * scale;

			float pressure = Clamp(driver.penPressure.load(), 0.0f, 1.0f);
			float radius = 3.5f + pressure * 4.0f;

			D2D1_COLOR_F halo = Theme::BrandHot();
			halo.a = 0.35f;
			renderer.FillCircle(dotX, dotY, radius + 4.0f, halo);
			renderer.FillCircle(dotX, dotY, radius, Theme::BrandHot());
			renderer.DrawCircle(dotX, dotY, radius, D2D1::ColorF(0xFFFFFF), 1.0f);
		}

		float ratio = area.screenWidth.value / area.screenHeight.value;
		wchar_t ratioBuf[32];
		swprintf_s(ratioBuf, L"%.3f:1", ratio);
		renderer.DrawText(ratioBuf, mappedX, mappedY, mappedW, mappedH,
			Theme::TextAccent(), renderer.pFontSmall, Renderer::AlignCenter);

		bool screenChanged = false;
		float oldScreenW = area.screenWidth.value;
		float oldScreenH = area.screenHeight.value;
		float oldScreenX = area.screenX.value;
		float oldScreenY = area.screenY.value;
		bool screenWidthChanged = false;
		bool screenHeightChanged = false;
		bool screenXChanged = false;
		bool screenYChanged = false;
		if (areaSingleColumn) {
			y = previewY + previewH + 12;
			screenWidthChanged = drawValueControl(area.screenWidth, cx, y, cw);
			screenChanged |= screenWidthChanged;
			y += valueControlStep;
			screenHeightChanged = drawValueControl(area.screenHeight, cx, y, cw);
			screenChanged |= screenHeightChanged;
			y += valueControlStep;
			if (area.customValues.value) {
				screenXChanged = drawValueControl(area.screenX, cx, y, cw);
				screenChanged |= screenXChanged;
				y += valueControlStep;
				screenYChanged = drawValueControl(area.screenY, cx, y, cw);
				screenChanged |= screenYChanged;
				y += valueControlStep;
			}
		} else {
			float controlX = cx + hw + 8;
			float controlW = hw - 8;
			screenWidthChanged = drawValueControl(area.screenWidth, controlX, previewY, controlW);
			screenHeightChanged = drawValueControl(area.screenHeight, controlX, previewY + valueControlStep, controlW);
			screenChanged |= screenWidthChanged;
			screenChanged |= screenHeightChanged;

			int screenRows = 2;
			if (area.customValues.value) {
				screenXChanged = drawValueControl(area.screenX, controlX, previewY + valueControlStep * 2.0f, controlW);
				screenYChanged = drawValueControl(area.screenY, controlX, previewY + valueControlStep * 3.0f, controlW);
				screenChanged |= screenXChanged;
				screenChanged |= screenYChanged;
				screenRows = 4;
			}
			float controlsH = valueControlStep * (float)screenRows - 6.0f;
			y = std::max(previewY + previewH, previewY + controlsH) + 16;
		}

		ClampScreenArea();
		area.screenX.animValue = area.screenX.value;
		area.screenY.animValue = area.screenY.value;
		if ((screenWidthChanged || screenHeightChanged) && !screenXChanged && !screenYChanged && !isDraggingArea) {
			if (area.autoCenter.value) {
				CenterScreenArea();
			}
			else if (area.customValues.value) {
				float centerX = oldScreenX + oldScreenW * 0.5f;
				float centerY = oldScreenY + oldScreenH * 0.5f;
				area.screenX.value = centerX - area.screenWidth.value * 0.5f;
				area.screenY.value = centerY - area.screenHeight.value * 0.5f;
				ClampScreenArea();
			}
			else {
				CenterScreenArea();
			}
		}
		if (screenChanged) {
			area.screenWidth.animValue = area.screenWidth.value;
			area.screenHeight.animValue = area.screenHeight.value;
			area.screenX.animValue = area.screenX.value;
			area.screenY.animValue = area.screenY.value;
			if ((screenWidthChanged || screenHeightChanged) && !area.lockAspect.value && area.screenHeight.value > 1.0f) {
				area.aspectRatio.value = Clamp(area.screenWidth.value / area.screenHeight.value, area.aspectRatio.minVal, area.aspectRatio.maxVal);
				area.aspectRatio.animValue = area.aspectRatio.value;
			}
			ApplyAspectLock(false);
			SendLiveAreaUpdate();
			settingsDebounceT = 0.4f; // full push + config save after the drag stops
		}
	}

	sec.Layout(cx, y, cw, L"TABLET AREA");
	y += sec.Draw(renderer);

	{
		float calW = 180.0f;
		float calH = 24.0f;
		float calX = cx + cw - calW;
		float calY = y - 30.0f;
		bool hover = PointInRect(mouseX, mouseY, calX, calY, calW, calH);
		D2D1_COLOR_F bg = hover ? Theme::AccentPrimary() : Theme::AccentDim();
		renderer.FillRoundedRect(calX, calY, calW, calH, 5, bg);
		renderer.DrawRoundedRect(calX, calY, calW, calH, 5,
			hover ? Theme::BorderAccent() : Theme::BorderSubtle());
		renderer.DrawText(L"Calibrate corners", calX, calY, calW, calH,
			hover ? D2D1::ColorF(0xFFFFFF) : Theme::TextPrimary(),
			renderer.pFontSmall, Renderer::AlignCenter);
		if (hover && mouseClicked) StartCalibration();
	}

	{

		DriverBridge::TabletInfo ti = driver.GetTabletInfo();
		float fullTabletW = (ti.width > 1.0f) ? ti.width : 152.0f;
		float fullTabletH = (ti.height > 1.0f) ? ti.height : 95.0f;

		float previewMaxW = areaSingleColumn ? (cw - 8) : (hw - 20);
		float tabletAspect = std::max(0.1f, fullTabletW / std::max(1.0f, fullTabletH));
		float previewW = previewMaxW;
		float previewH = previewW / tabletAspect;
		if (!areaSingleColumn) {
			float previewMaxH = Clamp(visibleContentH * 0.29f, 190.0f, 285.0f);
			if (previewH > previewMaxH) {
				previewH = previewMaxH;
				previewW = previewH * tabletAspect;
			}
		}
		float previewX = areaSingleColumn ? cx : cx + (previewMaxW - previewW) * 0.5f;
		float previewY = y;

		renderer.FillRoundedRect(previewX, previewY, previewW, previewH, 6, Theme::BgElevated());
		renderer.DrawRoundedRect(previewX, previewY, previewW, previewH, 6, Theme::BorderSubtle());

		float scale = previewW / fullTabletW;
		float areaW = area.tabletWidth.value * scale;
		float areaH = area.tabletHeight.value * scale;

		float centerX = (area.tabletX.value > 0.01f) ? area.tabletX.value : fullTabletW * 0.5f;
		float centerY = (area.tabletY.value > 0.01f) ? area.tabletY.value : fullTabletH * 0.5f;
		float areaX = previewX + (centerX - area.tabletWidth.value * 0.5f) * scale;
		float areaY = previewY + (centerY - area.tabletHeight.value * 0.5f) * scale;

		if (areaW > previewW) areaW = previewW;
		if (areaH > previewH) areaH = previewH;

		bool hoveringTabletArea = PointInRect(mouseX, mouseY, areaX, areaY, areaW, areaH);
		if (hoveringTabletArea && mouseClicked && !isDraggingArea) {
			PushUndoCheckpoint();
			isDraggingArea = true;
			dragTarget = 2;
			dragStartMouseX = mouseX;
			dragStartMouseY = mouseY;
			dragStartValX = centerX;
			dragStartValY = centerY;
			dragScale = 1.0f / scale;
		}
		if (isDraggingArea && dragTarget == 2) {
			float dx = (mouseX - dragStartMouseX) * dragScale;
			float dy = (mouseY - dragStartMouseY) * dragScale;
			float newX = dragStartValX + dx;
			float newY = dragStartValY + dy;
			float halfW = area.tabletWidth.value * 0.5f;
			float halfH = area.tabletHeight.value * 0.5f;
			if (!unlockAreaBounds.value) {
				if (newX - halfW < 0) newX = halfW;
				if (newY - halfH < 0) newY = halfH;
				if (newX + halfW > fullTabletW) newX = fullTabletW - halfW;
				if (newY + halfH > fullTabletH) newY = fullTabletH - halfH;
			}
			area.tabletX.value = newX;
			area.tabletY.value = newY;
			areaX = previewX + (newX - halfW) * scale;
			areaY = previewY + (newY - halfH) * scale;
		}

		float tabletAlpha = (hoveringTabletArea || (isDraggingArea && dragTarget == 2)) ? 0.34f : 0.22f;
		D2D1_COLOR_F tabHot = Theme::BrandHot();
		D2D1_COLOR_F tabCold = Theme::AccentSecondary();
		tabHot.a = tabletAlpha;
		tabCold.a = tabletAlpha;

		D2D1_MATRIX_3X2_F oldTransform = D2D1::Matrix3x2F::Identity();
		bool canRotatePreview = renderer.pRT != nullptr && areaW > 1.0f && areaH > 1.0f;
		if (canRotatePreview) {
			renderer.pRT->GetTransform(&oldTransform);
			float visualRotation = area.rotation.value;
			D2D1_POINT_2F center = D2D1::Point2F(areaX + areaW * 0.5f, areaY + areaH * 0.5f);
			renderer.pRT->SetTransform(D2D1::Matrix3x2F::Rotation(visualRotation, center) * oldTransform);
		}

		renderer.FillRoundedRect(areaX, areaY, areaW, areaH, 2, Theme::AccentDim());
		renderer.FillRectGradientH(areaX, areaY, areaW, areaH, tabHot, tabCold);
		renderer.DrawRoundedRect(areaX, areaY, areaW, areaH, 2, Theme::BrandHot(), 1.2f);
		renderer.DrawRoundedRect(areaX + 1, areaY + 1, areaW - 2, areaH - 2, 2, Theme::BorderAccent(), 0.9f);

		if (canRotatePreview) {
			renderer.pRT->SetTransform(oldTransform);
		}

		float tabRatio = area.tabletWidth.value / area.tabletHeight.value;
		wchar_t tabRatioBuf[32];
		swprintf_s(tabRatioBuf, L"%.3f:1", tabRatio);
		renderer.DrawText(tabRatioBuf, areaX, areaY, areaW, areaH,
			Theme::AccentSecondary(), renderer.pFontSmall, Renderer::AlignCenter);

		DrawLiveCursor(previewX, previewY, previewW, previewH, fullTabletW, fullTabletH);

		if (visualizerToggle.value) {
			DrawInputVisualizer(previewX, previewY, previewW, previewH);
		}

		bool tabletChanged = false;
		bool tabletWidthChanged = false;
		bool tabletHeightChanged = false;
		bool tabletXChanged = false;
		bool tabletYChanged = false;

		if (areaSingleColumn) {
			y = previewY + previewH + 12;
			tabletWidthChanged = drawValueControl(area.tabletWidth, cx, y, cw);
			y += valueControlStep;
			tabletHeightChanged = drawValueControl(area.tabletHeight, cx, y, cw);
			y += valueControlStep;
			tabletChanged = tabletWidthChanged || tabletHeightChanged;
			tabletXChanged = area.customValues.value
				? drawValueControl(area.tabletX, cx, y, cw)
				: drawInputControl(area.tabletX, cx, y, cw);
			tabletChanged |= tabletXChanged;
			y += area.customValues.value ? valueControlStep : 48.0f;
			tabletYChanged = area.customValues.value
				? drawValueControl(area.tabletY, cx, y, cw)
				: drawInputControl(area.tabletY, cx, y, cw);
			tabletChanged |= tabletYChanged;
			y += area.customValues.value ? valueControlStep : 48.0f;
		} else {
			float controlX = cx + hw + 8;
			float controlW = hw - 8;
			tabletWidthChanged = drawValueControl(area.tabletWidth, controlX, previewY, controlW);
			tabletHeightChanged = drawValueControl(area.tabletHeight, controlX, previewY + valueControlStep, controlW);
			tabletChanged = tabletWidthChanged || tabletHeightChanged;

			tabletXChanged = area.customValues.value
				? drawValueControl(area.tabletX, controlX, previewY + valueControlStep * 2.0f, controlW)
				: drawInputControl(area.tabletX, controlX, previewY + valueControlStep * 2.0f, controlW);
			tabletYChanged = area.customValues.value
				? drawValueControl(area.tabletY, controlX, previewY + valueControlStep * 3.0f, controlW)
				: drawInputControl(area.tabletY, controlX, previewY + valueControlStep * 3.0f, controlW);
			tabletChanged |= tabletXChanged;
			tabletChanged |= tabletYChanged;
			int tabletRows = 4;

			float controlsH = valueControlStep * (float)tabletRows - 6.0f;
			y = std::max(previewY + previewH, previewY + controlsH) + 16;
		}

		if (tabletWidthChanged || tabletHeightChanged || area.lockAspect.value) {
			ApplyAspectLock(tabletHeightChanged && !tabletWidthChanged);
		}
		if (tabletChanged) {
			SendLiveAreaUpdate();
			settingsDebounceT = 0.4f;
		}
	}

	DrawConfigManager(cx, y, cw);
	y += 8.0f;

	sec.Layout(cx, y, cw, L"OPTIONS");
	y += sec.Draw(renderer);

	float optionW = areaSingleColumn ? cw : hw - 8;
	float optionRightX = areaSingleColumn ? cx : cx + hw + 8;

	area.rotation.y = y; area.rotation.x = cx; area.rotation.width = optionW;
	if (area.rotation.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) {
		ApplyAllSettings();
	}
	area.rotation.Draw(renderer);

	if (areaSingleColumn)
		y += 48.0f;

	area.lockAspect.y = y; area.lockAspect.x = optionRightX;
	if (area.lockAspect.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		ApplyAspectLock(false);
		ApplyAllSettings();
	}
	area.lockAspect.Draw(renderer);
	y += 36.0f;

	if (area.lockAspect.value) {
		area.aspectRatio.y = y;
		area.aspectRatio.x = cx;
		area.aspectRatio.width = cw;
		if (area.aspectRatio.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) {
			ApplyAspectLock(false);
			ApplyAllSettings();
		}
		area.aspectRatio.Draw(renderer);
		y += 48.0f;
	}

	forceFullArea.y = y; forceFullArea.x = cx;
	if (forceFullArea.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		if (forceFullArea.value) {
			DriverBridge::TabletInfo ti = driver.GetTabletInfo();
			float fW = (ti.width > 1.0f) ? ti.width : 152.0f;
			float fH = (ti.height > 1.0f) ? ti.height : 95.25f;
			area.tabletWidth.value = fW;
			area.tabletHeight.value = fH;
			area.tabletX.value = fW * 0.5f;
			area.tabletY.value = fH * 0.5f;
			ApplyAspectLock(false);
		}
		ApplyAllSettings();
	}
	forceFullArea.Draw(renderer);

	areaClipping.y = y; areaClipping.x = cx + hw + 8;
	if (areaClipping.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		ApplyAllSettings();
	}
	areaClipping.Draw(renderer);
	y += 36;

	areaLimiting.y = y; areaLimiting.x = cx;
	if (areaLimiting.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		if (areaLimiting.value) areaClipping.value = true;
		ApplyAllSettings();
	}
	areaLimiting.Draw(renderer);

	visualizerToggle.y = y; visualizerToggle.x = cx + hw + 8;
	visualizerToggle.Update(mouseX, mouseY, mouseClicked, deltaTime);
	visualizerToggle.Draw(renderer);
	y += 36;

	unlockAreaBounds.y = y; unlockAreaBounds.x = cx;
	if (unlockAreaBounds.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		// re-derive slider bounds for the new mode, then push to the service
		ClampScreenArea();
		{
			DriverBridge::TabletInfo ti = driver.GetTabletInfo();
			if (ti.width > 1.0f && ti.height > 1.0f)
				ClampTabletAreaToFull(ti.width, ti.height);
		}
		ApplyAllSettings();
		AutoSaveConfig();
	}
	unlockAreaBounds.Draw(renderer);
	y += 36;

	sec.Layout(cx, y, cw, L"OUTPUT MODE");
	y += sec.Draw(renderer);

	outputMode.x = cx; outputMode.y = y;

	int modeOptionCount = outputMode.optionCount > 0 ? outputMode.optionCount : 1;
	float modeBtnW = (cw - 6.0f * (modeOptionCount - 1)) / (float)modeOptionCount;
	if (modeBtnW < 60.0f) modeBtnW = 60.0f;
	if (outputMode.Update(mouseX, mouseY, mouseClicked, deltaTime, modeBtnW) >= 0) {
		ApplyAllSettings();
		CheckVMultiModeSelected();
	}
	outputMode.Draw(renderer, modeBtnW);

	if ((outputMode.selected == 2 || outputMode.selected == 3) && vmultiCheckDone && !vmultiInstalled) {
		y += 32;
		renderer.FillRoundedRect(cx, y, cw, 28, 6, D2D1::ColorF(0.9f, 0.35f, 0.2f, 0.12f));
		renderer.DrawRoundedRect(cx, y, cw, 28, 6, D2D1::ColorF(0.9f, 0.35f, 0.2f, 0.3f));
		renderer.DrawText(L"\xE7BA", cx + 10, y, 18, 28, Theme::Warning(), renderer.pFontIcon, Renderer::AlignCenter);
		const wchar_t* warning = (outputMode.selected == 3)
			? L"Raw Absolute requires the VMulti driver. Install VMulti to use this mode."
			: L"Windows Ink requires VMulti driver. Install VMulti to use this mode.";
		renderer.DrawText(warning,
			cx + 32, y, cw - 44, 28, Theme::Warning(), renderer.pFontSmall);
	}
	if (outputMode.selected == 1 && driver.wacomDriverMode.load()) {
		// the tablet enumerated in "Wacom drivers installed" mode: the official
		// Wacom software keeps injecting absolute pen input and wins over our
		// relative SendInput moves, so Relative looks like it does nothing
		y += 32;
		const float warnH = 44.0f;
		renderer.FillRoundedRect(cx, y, cw, warnH, 6, D2D1::ColorF(0.9f, 0.35f, 0.2f, 0.12f));
		renderer.DrawRoundedRect(cx, y, cw, warnH, 6, D2D1::ColorF(0.9f, 0.35f, 0.2f, 0.3f));
		renderer.DrawText(L"\xE7BA", cx + 10, y, 18, warnH, Theme::Warning(), renderer.pFontIcon, Renderer::AlignCenter);
		renderer.DrawText(L"Official Wacom driver is active and overrides Relative mode with absolute pen input. Close Wacom services (Doctor tab) or uninstall the Wacom driver.",
			cx + 32, y, cw - 44, warnH, Theme::Warning(), renderer.pFontSmall);
		y += warnH;
	}
	y += 36;

	areaContentH = (y + areaScrollY) - yStart + 40;
}

void AetherApp::DrawSettingsPanel() {
	float cx = Theme::Size::SidebarWidth + Theme::Size::Padding;
	float cw = Theme::Runtime::WindowWidth - Theme::Size::SidebarWidth - Theme::Size::Padding * 2;
	float hw = (cw - Theme::Size::Padding) * 0.5f;
	float yStart = Theme::Size::HeaderHeight + Theme::Size::Padding;
	float y = yStart - settingsScrollY;

	SectionHeader sec;

	sec.Layout(cx, y, cw, L"BUTTON MAPPING");
	y += sec.Draw(renderer);

	{
		CycleSelector* btns[3] = { &buttonTip, &buttonBottom, &buttonTop };
		const wchar_t* labels[3] = { L"Pen Tip", L"Bottom", L"Top" };
		float gap = 8.0f;
		float cellW = (cw - gap * 2.0f) / 3.0f;
		float rowH = 38.0f;
		for (int bi = 0; bi < 3; ++bi) {
			CycleSelector& btn = *btns[bi];
			float boxX = cx + bi * (cellW + gap);
			btn.x = boxX; btn.y = y; btn.width = cellW;
			bool capturing = (capturingButtonMap == bi);
			bool valHover = PointInRect(mouseX, mouseY, boxX, y, cellW, rowH);
			const wchar_t* val;
			D2D1_COLOR_F bg, border, nameCol, valCol;
			if (capturing) {
				bg = Theme::AccentPrimary(); border = Theme::BorderAccent();
				nameCol = D2D1::ColorF(1,1,1,0.85f); valCol = D2D1::ColorF(0xFFFFFF);
				val = L"press key...";
			} else if (valHover) {
				bg = Theme::BgHover(); border = Theme::BorderNormal(); nameCol = Theme::TextSecondary(); valCol = Theme::AccentPrimary();
				val = (btn.selected >= 0 && btn.selected < btn.optionCount) ? btn.options[btn.selected] : L"Disable";
			} else {
				bg = Theme::BgElevated(); border = Theme::BorderSubtle(); nameCol = Theme::TextMuted(); valCol = Theme::TextPrimary();
				val = (btn.selected >= 0 && btn.selected < btn.optionCount) ? btn.options[btn.selected] : L"Disable";
			}
			renderer.FillRoundedRect(boxX, y, cellW, rowH, 6, bg);
			renderer.DrawRoundedRect(boxX, y, cellW, rowH, 6, border);
			renderer.DrawText(labels[bi], boxX + 8, y + 4, cellW - 16, 12, nameCol, renderer.pFontSmall);
			renderer.DrawText(val, boxX + 8, y + 18, cellW - 16, 16, valCol, renderer.pFontSmall, Renderer::AlignLeft);
			if (mouseClicked && valHover) {
				if (capturing) capturingButtonMap = -1;
				else capturingButtonMap = bi;
			}
		}
	}
	y += 48;
	renderer.DrawText(L"Click a button to set a bind - press Esc while capturing to unbind", cx, y, cw, 16, Theme::TextMuted(), renderer.pFontSmall);
	y += 22;

	sec.Layout(cx, y, cw, L"PEN SETTINGS");
	y += sec.Draw(renderer);

	tipThreshold.y = y; tipThreshold.x = cx; tipThreshold.width = hw - 8;
	if (tipThreshold.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) ApplyAllSettings();
	tipThreshold.Draw(renderer);
	y += 48;

	sec.Layout(cx, y, cw, L"UI SCALE"); y += sec.Draw(renderer);
	dpiScale.x = cx;
	dpiScale.y = y;
	dpiScale.width = cw;
	if (dpiScale.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) {
		ApplyDpiScale();
		AutoSaveConfig();
	}
	dpiScale.Draw(renderer);
	y += 52;

	sec.Layout(cx, y, cw, L"THEME"); y += sec.Draw(renderer);
	DrawThemeSelector(cx, y, cw);


	sec.Layout(cx, y, cw, L"ACCENT EFFECT"); y += sec.Draw(renderer);
	{
		const wchar_t* accentModes[] = { L"Static", L"Breathing", L"Wave" };
		DrawSegmentedRow(accentModes, 3, &accentAnimMode, cx, y, cw);
		y += 34;
	}

	sec.Layout(cx, y, cw, L"PERFORMANCE"); y += sec.Draw(renderer);
	{
		perfToggle.x = cx; perfToggle.y = y;
		perfToggle.label = L"Performance mode (disable effects)";
		perfToggle.tooltip = L"Turns off accent animation, background image and idle redraws. Best for low-end machines.";
		if (perfToggle.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			perfMode = perfToggle.value ? 1 : 0;
			ApplyAnimationSpeedMode();
			ApplyPerfTweaks();
			AutoSaveConfig();
		}
		perfToggle.Draw(renderer);
		y += 34;

		aaToggle.x = cx; aaToggle.y = y;
		aaToggle.label = L"Smooth rendering (antialiasing)";
		aaToggle.tooltip = L"Text and shape smoothing. High frame rates, effects and smoothing may affect performance on weak machines.";
		if (aaToggle.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			renderer.SetSmoothRendering(aaToggle.value);
			AutoSaveConfig();
		}
		aaToggle.Draw(renderer);
		y += 34;

	}

	sec.Layout(cx, y, cw, L"ANIMATION SPEED"); y += sec.Draw(renderer);
	{
		const wchar_t* animModes[] = { L"Full", L"Calm", L"Off" };
		int prevAnimMode = animSpeedMode;
		DrawSegmentedRow(animModes, 3, &animSpeedMode, cx, y, cw);
		if (animSpeedMode != prevAnimMode) {
			ApplyAnimationSpeedMode();
			AutoSaveConfig();
		}
		y += 34;
	}

	sec.Layout(cx, y, cw, L"BACKGROUND"); y += sec.Draw(renderer);
	{
		bgImageOpacity.x = cx; bgImageOpacity.y = y; bgImageOpacity.width = cw;
		if (bgImageOpacity.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) AutoSaveConfig();
		bgImageOpacity.Draw(renderer);
		y += 52;
		float bgBtnW = (cw - 16.0f) / 3.0f;
		bgImageBtn.Layout(cx, y, bgBtnW, 26, L"Choose Image", false);
		if (bgImageBtn.Update(mouseX, mouseY, mouseClicked, deltaTime))
			ChooseBackgroundImage();
		bgImageBtn.Draw(renderer);
		bgUrlBtn.Layout(cx + bgBtnW + 8.0f, y, bgBtnW, 26, L"From URL", false);
		if (bgUrlBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			bgUrlModalOpen = true;
			wcscpy_s(bgUrlInput.buffer, bgImageUrl.c_str());
			bgUrlInput.cursor = (int)bgImageUrl.length();
			bgUrlInput.ClearSel();
			bgUrlInput.focused = true;
			bgUrlStatus.clear();
		}
		bgUrlBtn.Draw(renderer);
		bgClearBtn.Layout(cx + (bgBtnW + 8.0f) * 2.0f, y, bgBtnW, 26, L"Clear Image", false);
		if (bgClearBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			if (bgImageBitmap) { bgImageBitmap->Release(); bgImageBitmap = nullptr; }
			for (ID2D1Bitmap* b : bgGifBitmaps) if (b) b->Release();
			bgGifBitmaps.clear(); bgGifDelays.clear(); bgGifFramesBuf.clear();
			bgIsGif = false; bgGifFrame = 0; bgGifElapsed = 0.0;
			bgLastPixels.clear(); bgLastPixels.shrink_to_fit(); bgLastW = bgLastH = 0;
			bgImagePath.clear();
			bgImageUrl.clear();
			bgImageLoaded = false;
			DeleteFileW(GetBgCachePath().c_str());
			AutoSaveConfig();
		}
		bgClearBtn.Draw(renderer);
		y += 32;
		if (!bgImagePath.empty()) {
			if (bgImageFailed)
				renderer.DrawText(bgImageErrorText, cx, y, cw, 18, Theme::Error(), renderer.pFontSmall);
			else
				renderer.DrawText(bgImagePath.c_str(), cx, y, cw, 18, Theme::TextMuted(), renderer.pFontSmall);
		}
		y += 20;
	}

	sec.Layout(cx, y, cw, L"PARTICLES"); y += sec.Draw(renderer);
	{
		const wchar_t* particleNames[] = { L"Stars", L"Fireflies", L"Dust", L"None" };
		int numStyles = 4;
		float pbtnW = (cw - (numStyles - 1) * 4.0f) / (float)numStyles;
		for (int i = 0; i < numStyles; i++) {
			float bx = cx + i * (pbtnW + 4.0f);
			bool isActive = (i == particleStyle);
			bool hovered = PointInRect(mouseX, mouseY, bx, y, pbtnW, 26);
			if (isActive) {
				renderer.FillRoundedRect(bx, y, pbtnW, 26, 6, Theme::AccentPrimary());
				renderer.DrawText(particleNames[i], bx, y, pbtnW, 26, D2D1::ColorF(0xFFFFFF), renderer.pFontSmall, Renderer::AlignCenter);
			} else {
				D2D1_COLOR_F bg = hovered ? Theme::BgHover() : Theme::BgElevated();
				renderer.FillRoundedRect(bx, y, pbtnW, 26, 6, bg);
				renderer.DrawRoundedRect(bx, y, pbtnW, 26, 6, Theme::BorderSubtle());
				D2D1_COLOR_F tc = hovered ? Theme::TextPrimary() : Theme::TextMuted();
				renderer.DrawText(particleNames[i], bx, y, pbtnW, 26, tc, renderer.pFontSmall, Renderer::AlignCenter);
			}
			if (hovered && mouseClicked) {
				particleStyle = i;
				AutoSaveConfig();
			}
		}
		y += 38;
	}

	settingsContentH = (y + settingsScrollY) - yStart + 40;
	ClampScrollOffsets();
}

void AetherApp::SaveConfig(const std::wstring& path) {
	// presets live inside the config as "PresetN.Key=Value" lines - keep them
	std::vector<std::string> presetLines;
	{
		std::ifstream old(path);
		if (old.is_open()) {
			std::string line;
			while (std::getline(old, line)) {
				if (line.rfind("Preset", 0) == 0 && line.find('=') != std::string::npos)
					presetLines.push_back(line);
			}
		}
	}
	std::ofstream f(path);
	if (!f.is_open()) return;

	f << "# Aether Tablet Driver Config\n";
	f << "TabletWidth=" << area.tabletWidth.value << "\n";
	f << "TabletHeight=" << area.tabletHeight.value << "\n";
	f << "TabletX=" << area.tabletX.value << "\n";
	f << "TabletY=" << area.tabletY.value << "\n";
	f << "ScreenWidth=" << area.screenWidth.value << "\n";
	f << "ScreenHeight=" << area.screenHeight.value << "\n";
	f << "ScreenX=" << area.screenX.value << "\n";
	f << "ScreenY=" << area.screenY.value << "\n";
	f << "CustomValues=" << (int)area.customValues.value << "\n";
	f << "AutoCenter=" << (int)area.autoCenter.value << "\n";
	f << "Rotation=" << area.rotation.value << "\n";
	f << "OutputMode=" << outputMode.selected << "\n";
	f << "ButtonTip=" << buttonTip.selected << "\n";
	f << "ButtonBottom=" << buttonBottom.selected << "\n";
	f << "ButtonTop=" << buttonTop.selected << "\n";
	f << "ForceFullArea=" << (int)forceFullArea.value << "\n";
	f << "AreaClipping=" << (int)areaClipping.value << "\n";
	f << "UnlockAreaBounds=" << (int)unlockAreaBounds.value << "\n";
	f << "AreaLimiting=" << (int)areaLimiting.value << "\n";
	f << "TipThreshold=" << tipThreshold.value << "\n";
	f << "Overclock=" << (int)overclockEnabled.value << "\n";
	f << "OverclockHz=" << overclockHz.value << "\n";
	f << "PenRateLimit=" << (int)penRateLimitEnabled.value << "\n";
	f << "PenRateLimitHz=" << penRateLimitHz.value << "\n";
	f << "LockAspect=" << (int)area.lockAspect.value << "\n";
	f << "AspectRatio=" << area.aspectRatio.value << "\n";
	f << "AccentR=" << Theme::Custom::AccentR << "\n";
	f << "AccentG=" << Theme::Custom::AccentG << "\n";
	f << "AccentB=" << Theme::Custom::AccentB << "\n";
	for (int i = 0; i < uiThemeCount; i++) {
		if (!themeEdited[i]) continue;
		// 6 editable slots as RRGGBB; loaded back before the UITheme line applies
		f << "ThemeEdit" << i << "=";
		for (int s = 0; s < THEME_SLOT_COUNT; s++) {
			float r = 0, g = 0, b = 0;
			GetThemeSlotColor(uiThemes[i], s, r, g, b);
			if (s) f << " ";
			char hex[8];
			sprintf_s(hex, "%02X%02X%02X", (int)(r * 255 + 0.5f), (int)(g * 255 + 0.5f), (int)(b * 255 + 0.5f));
			f << hex;
		}
		f << "\n";
	}
	f << "UITheme=" << currentTheme << "\n";
	f << "DpiScale=" << dpiScale.value << "\n";

	f << "SelectedDisplayTarget=" << selectedDisplayTarget << "\n";
	if (selectedDisplayTarget >= 0 && selectedDisplayTarget < (int)displayTargets.size()) {
		const DisplayTarget& dt = displayTargets[selectedDisplayTarget];
		int cb = WideCharToMultiByte(CP_UTF8, 0, dt.label.c_str(), -1, nullptr, 0, nullptr, nullptr);
		std::string utf8;
		if (cb > 0) {
			utf8.assign((size_t)(cb - 1), '\0');
			WideCharToMultiByte(CP_UTF8, 0, dt.label.c_str(), -1, utf8.data(), cb, nullptr, nullptr);
		}
		f << "DisplayTargetLabel=" << utf8 << "\n";
		f << "DisplayTargetRect=" << dt.x << " " << dt.y << " "
		                          << dt.width << " " << dt.height << "\n";
	}

	f << "\n";
	f << "SmoothingEnabled=" << (int)filters.smoothingEnabled.value << "\n";
	f << "SmoothingLatency=" << filters.smoothingLatency.value << "\n";
	f << "SmoothingInterval=" << filters.smoothingInterval.value << "\n";
	f << "AntichatterEnabled=" << (int)filters.antichatterEnabled.value << "\n";
	f << "AntichatterStrength=" << filters.antichatterStrength.value << "\n";
	f << "AntichatterMultiplier=" << filters.antichatterMultiplier.value << "\n";


	f << "NoiseEnabled=" << (int)filters.noiseEnabled.value << "\n";
	f << "NoiseBuffer=" << filters.noiseBuffer.value << "\n";
	f << "NoiseThreshold=" << filters.noiseThreshold.value << "\n";
	f << "NoiseIterations=" << filters.noiseIterations.value << "\n";



	f << "ReconstructorEnabled=" << (int)filters.reconstructorEnabled.value << "\n";
	f << "ReconStrength=" << filters.reconStrength.value << "\n";
	f << "ReconSmooth=" << filters.reconSmooth.value << "\n";
	f << "ReconReverseEma=" << filters.reconReverseEma.value << "\n";
	

	f << "TemporalEnabled=" << (int)filters.temporalEnabled.value << "\n";
	f << "TemporalPrediction=" << filters.temporalPrediction.value << "\n";
	f << "TemporalSmoothing=" << filters.temporalSmoothing.value << "\n";
	f << "TemporalReverseEma=" << filters.temporalReverseEma.value << "\n";
	f << "TemporalFollow=" << filters.temporalFollow.value << "\n";
	f << "PredictionEnabled=" << (int)filters.predictionEnabled.value << "\n";
	f << "PredictionStrength=" << filters.predictionStrength.value << "\n";
	f << "PredictionSharpness=" << filters.predictionSharpness.value << "\n";
	f << "JitterStabEnabled=" << (int)filters.jitterStabEnabled.value << "\n";
	f << "JitterStabRadius=" << filters.jitterStabRadius.value << "\n";
	f << "JitterStabRelease=" << filters.jitterStabRelease.value << "\n";
	f << "LazyMouseEnabled=" << (int)filters.lazyMouseEnabled.value << "\n";
	f << "LazyMouseRadius=" << filters.lazyMouseRadius.value << "\n";
	f << "LazyMouseSmooth=" << filters.lazyMouseSmooth.value << "\n";
	f << "PressureCurveEnabled=" << (int)filters.pressureCurveEnabled.value << "\n";
	f << "PressureExponent=" << filters.pressureExponent.value << "\n";
	f << "PressureMin=" << filters.pressureMin.value << "\n";
	f << "PressureMax=" << filters.pressureMax.value << "\n";


	f << "\n";
	f << "AetherEnabled=" << (int)aether.enabled.value << "\n";
	f << "AetherStabilizer=" << (int)aether.stabilizerEnabled.value << "\n";
	f << "AetherStability=" << aether.stabilizerStability.value << "\n";
	f << "AetherSensitivity=" << aether.stabilizerSensitivity.value << "\n";
	f << "AetherSnapping=" << (int)aether.snappingEnabled.value << "\n";
	f << "AetherSnapInner=" << aether.snappingInner.value << "\n";
	f << "AetherSnapOuter=" << aether.snappingOuter.value << "\n";

	for (int i = 0; i < kConfigHotkeyCount; ++i) {
		f << "HotkeySlot" << (i + 1) << "="
		  << configHotkeys[i].mods << " " << configHotkeys[i].vk << "\n";
	}
	for (int i = 0; i < kActionHotkeyCount; ++i) {
		f << "ActionHotkey" << (i + 1) << "="
		  << actionHotkeys[i].actionIndex << " " << actionHotkeys[i].mods << " " << actionHotkeys[i].vk << "\n";
	}
	f << "Visualizer=" << (int)visualizerToggle.value << "\n";
	f << "ParticleStyle=" << particleStyle << "\n";
	f << "AccentAnim=" << accentAnimMode << "\n";
	f << "AnimSpeed=" << animSpeedMode << "\n";
	f << "PerfMode=" << perfMode << "\n";
	
	f << "Smooth=" << (aaToggle.value ? 1 : 0) << "\n";
	f << "BgImage=" << WideToUtf8(bgImagePath) << "\n";
	f << "BgImageOpacity=" << bgImageOpacity.value << "\n";
	f << "BgImageURL=" << WideToUtf8(bgImageUrl) << "\n";

	f << "\n";
	f << "PluginRepoOwner=" << WideToUtf8(pluginRepoOwner) << "\n";
	f << "PluginRepoName=" << WideToUtf8(pluginRepoName) << "\n";
	f << "PluginRepoRef=" << WideToUtf8(pluginRepoRef) << "\n";
	for (const PluginEntry& plugin : pluginEntries) {
		f << "PluginEnabled." << WideToUtf8(plugin.key) << "=" << (int)plugin.enabled.value << "\n";
		for (const auto& option : plugin.options) {
			f << "PluginOption." << WideToUtf8(plugin.key) << "." << option.key << "="
				<< (option.kind == PluginEntry::PluginOption::ToggleOption ? (option.toggle.value ? 1.0f : 0.0f) : option.slider.value)
				<< "\n";
		}
	}

	for (const std::string& pl : presetLines)
		f << pl << "\n";

	f.close();
}

void AetherApp::LoadConfig(const std::wstring& path) {
	driver.DebugLog("CFG", "LoadConfig: [%S]", path.c_str());
	std::ifstream f(path);
	if (!f.is_open()) { driver.DebugLog("CFG", "LoadConfig: FAILED to open"); return; }

	float loadedAccentR = Theme::Custom::AccentR;
	float loadedAccentG = Theme::Custom::AccentG;
	float loadedAccentB = Theme::Custom::AccentB;
	bool hasLoadedAccent = false;

	int loadedDisplayIndex = -1;
	std::wstring loadedDisplayLabel;
	bool hasLoadedDisplayRect = false;
	float loadedDisplayX = 0, loadedDisplayY = 0, loadedDisplayW = 0, loadedDisplayH = 0;

	std::string line;
	while (std::getline(f, line)) {
		if (line.empty() || line[0] == '#') continue;
		size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		std::string key = line.substr(0, eq);
		std::string rawValue = line.substr(eq + 1);
		if (key.rfind("ThemeEdit", 0) == 0) {
			int idx = atoi(key.c_str() + 9);
			if (idx >= 0 && idx < uiThemeCount) {
				std::istringstream ts(rawValue);
				std::string tok;
				for (int s = 0; s < THEME_SLOT_COUNT && ts >> tok; s++) {
					unsigned ri = 0, gi = 0, bi = 0;
					if (tok.size() < 6) break;
					sscanf_s(tok.c_str(), "%02x%02x%02x", &ri, &gi, &bi);
					SetThemeSlotColor(uiThemes[idx], s, ri / 255.0f, gi / 255.0f, bi / 255.0f);
				}
				themeEdited[idx] = true;
			}
			continue;
		}
		if (key == "BgImageURL") {
			bgImageUrl = Utf8ToWide(rawValue);
			continue;
		}
		if (key == "BgImage") {
			// string key: must run before the stof() gate below, or the line is silently dropped
			bgImagePath = Utf8ToWide(rawValue);
			bgImageLoaded = false;
			bgRetriedPath = false;
			driver.DebugLog("BGIMG", "config path: %S", bgImagePath.c_str());
			continue;
		}
		if (key == "PluginRepoOwner") {
			pluginRepoOwner = Utf8ToWide(rawValue);
			continue;
		}
		if (key == "PluginRepoName") {
			pluginRepoName = Utf8ToWide(rawValue);
			continue;
		}
		if (key == "PluginRepoRef") {
			pluginRepoRef = Utf8ToWide(rawValue);
			continue;
		}
		if (key == "DisplayTargetLabel") {
			loadedDisplayLabel = Utf8ToWide(rawValue);
			continue;
		}
		if (key == "DisplayTargetRect") {
			float dx = 0, dy = 0, dw = 0, dh = 0;
			if (sscanf_s(rawValue.c_str(), "%f %f %f %f", &dx, &dy, &dw, &dh) == 4) {
				loadedDisplayX = dx; loadedDisplayY = dy;
				loadedDisplayW = dw; loadedDisplayH = dh;
				hasLoadedDisplayRect = true;
			}
			continue;
		}

		float val = 0.0f;
		try {
			val = std::stof(rawValue);
		}
		catch (...) {
			continue;
		}

		if (key == "TabletWidth") area.tabletWidth.value = val;
		else if (key == "TabletHeight") area.tabletHeight.value = val;
		else if (key == "TabletX") area.tabletX.value = val;
		else if (key == "TabletY") area.tabletY.value = val;
		else if (key == "ScreenWidth") area.screenWidth.value = val;
		else if (key == "ScreenHeight") area.screenHeight.value = val;
		else if (key == "ScreenX") area.screenX.value = val;
		else if (key == "ScreenY") area.screenY.value = val;
		else if (key == "CustomValues") area.customValues.value = (val > 0.5f);
		else if (key == "AutoCenter") area.autoCenter.value = (val > 0.5f);
		else if (key == "Rotation") area.rotation.value = val;
		else if (key == "OutputMode") outputMode.selected = (int)val;
		else if (key == "ButtonTip") buttonTip.selected = (int)val;
		else if (key == "ButtonBottom") buttonBottom.selected = (int)val;
		else if (key == "ButtonTop") buttonTop.selected = (int)val;
		else if (key == "ForceFullArea") forceFullArea.value = (val > 0.5f);
		else if (key == "AreaClipping") areaClipping.value = (val > 0.5f);
		else if (key == "AreaLimiting") areaLimiting.value = (val > 0.5f);
		else if (key == "UnlockAreaBounds") unlockAreaBounds.value = (val > 0.5f);
		else if (key == "TipThreshold") tipThreshold.value = val;
		else if (key == "Overclock") overclockEnabled.value = (val > 0.5f);
		else if (key == "OverclockHz") overclockHz.value = val;
		else if (key == "PenRateLimit") penRateLimitEnabled.value = (val > 0.5f);
		else if (key == "PenRateLimitHz") penRateLimitHz.value = val;
		else if (key == "LockAspect") area.lockAspect.value = (val > 0.5f);
		else if (key == "AspectRatio") area.aspectRatio.value = Clamp(val, area.aspectRatio.minVal, area.aspectRatio.maxVal);
		else if (key == "AccentR") { loadedAccentR = Clamp(val, 0.0f, 1.0f); hasLoadedAccent = true; }
		else if (key == "AccentG") { loadedAccentG = Clamp(val, 0.0f, 1.0f); hasLoadedAccent = true; }
		else if (key == "AccentB") { loadedAccentB = Clamp(val, 0.0f, 1.0f); hasLoadedAccent = true; }
		else if (key == "UITheme") {
			int idx = (int)val;
			if (idx < 0 || idx >= uiThemeCount) idx = 0;
			currentTheme = idx;
			Theme::ApplyTheme(uiThemes[idx]);
		}
		else if (key == "DpiScale") {
			dpiScale.value = Clamp(val, dpiScale.minVal, dpiScale.maxVal);
			// ponytail: min-value 75 is a leftover from the old double-scale bug era;
			// on a high-DPI system that keeps the UI shrunk - snap it to the system scale
			float sysScale = GetSystemDpiScale() * 100.0f;
			if (dpiScale.value <= dpiScale.minVal + 0.01f && sysScale > dpiScale.minVal + 0.01f) {
				driver.DebugLog("CFG", "DpiScale %d was the stale minimum, migrating to system %.1f",
				(int)dpiScale.value, sysScale);
				dpiScale.value = Clamp(sysScale, dpiScale.minVal, dpiScale.maxVal);
			}
			dpiScale.animValue = dpiScale.value;
		}
		else if (key == "SelectedDisplayTarget") {
			loadedDisplayIndex = (int)val;
		}
		else if (key == "DpiScaleMode") {
			int idx = (int)val;
			float legacyValues[] = { GetSystemDpiScale() * 100.0f, 100.0f, 125.0f, 150.0f, 175.0f, 200.0f };
			if (idx < 0 || idx > 5) idx = 0;
			dpiScale.value = Clamp(legacyValues[idx], dpiScale.minVal, dpiScale.maxVal);
			dpiScale.animValue = dpiScale.value;
		}
		else if (key == "SmoothingEnabled") filters.smoothingEnabled.value = (val > 0.5f);
		else if (key == "SmoothingLatency") filters.smoothingLatency.value = val;
		else if (key == "SmoothingInterval") filters.smoothingInterval.value = val;
		else if (key == "AntichatterEnabled") filters.antichatterEnabled.value = (val > 0.5f);
		else if (key == "AntichatterStrength") filters.antichatterStrength.value = val;
		else if (key == "AntichatterMultiplier") filters.antichatterMultiplier.value = val;
		else if (key == "NoiseEnabled") filters.noiseEnabled.value = (val > 0.5f);
		else if (key == "NoiseBuffer") filters.noiseBuffer.value = val;
		else if (key == "NoiseThreshold") filters.noiseThreshold.value = val;
		else if (key == "NoiseIterations") filters.noiseIterations.value = val;

		else if (key == "ReconstructorEnabled") filters.reconstructorEnabled.value = (val > 0.5f);
		else if (key == "ReconStrength") filters.reconStrength.value = val;
		else if (key == "ReconSmooth") filters.reconSmooth.value = val;
		else if (key == "ReconReverseEma") filters.reconReverseEma.value = val;
		else if (key == "TemporalEnabled") filters.temporalEnabled.value = (val > 0.5f);
		else if (key == "TemporalPrediction") filters.temporalPrediction.value = val;
		else if (key == "TemporalSmoothing") filters.temporalSmoothing.value = val;
		else if (key == "TemporalReverseEma") filters.temporalReverseEma.value = val;
		else if (key == "TemporalFollow") filters.temporalFollow.value = val;
		else if (key == "PredictionEnabled") filters.predictionEnabled.value = (val > 0.5f);
		else if (key == "PredictionStrength") filters.predictionStrength.value = val;
		else if (key == "PredictionSharpness") filters.predictionSharpness.value = val;
		else if (key == "JitterStabEnabled") filters.jitterStabEnabled.value = (val > 0.5f);
		else if (key == "JitterStabRadius") filters.jitterStabRadius.value = val;
		else if (key == "JitterStabRelease") filters.jitterStabRelease.value = val;
		else if (key == "LazyMouseEnabled") filters.lazyMouseEnabled.value = (val > 0.5f);
		else if (key == "LazyMouseRadius") filters.lazyMouseRadius.value = val;
		else if (key == "LazyMouseSmooth") filters.lazyMouseSmooth.value = val;
		else if (key == "PressureCurveEnabled") filters.pressureCurveEnabled.value = (val > 0.5f);
		else if (key == "PressureExponent") filters.pressureExponent.value = val;
		else if (key == "PressureMin") filters.pressureMin.value = val;
		else if (key == "PressureMax") filters.pressureMax.value = val;
		else if (key == "AetherEnabled") aether.enabled.value = (val > 0.5f);
		else if (key == "AetherStabilizer") aether.stabilizerEnabled.value = (val > 0.5f);
		else if (key == "AetherStability") aether.stabilizerStability.value = val;
		else if (key == "AetherSensitivity") aether.stabilizerSensitivity.value = val;
		else if (key == "AetherSnapping") aether.snappingEnabled.value = (val > 0.5f);
		else if (key == "AetherSnapInner") aether.snappingInner.value = val;
		else if (key == "AetherSnapOuter") aether.snappingOuter.value = val;
		else if (key.rfind("HotkeySlot", 0) == 0) {
			int slot = atoi(key.c_str() + 10);
			if (slot >= 1 && slot <= kConfigHotkeyCount) {
				unsigned int m = 0, vk = 0;
				if (sscanf_s(rawValue.c_str(), "%u %u", &m, &vk) == 2) {
					configHotkeys[slot - 1].mods = m;
					configHotkeys[slot - 1].vk   = vk;
				}
			}
		}
		else if (key.rfind("ActionHotkey", 0) == 0) {
			int slot = atoi(key.c_str() + 12);
			if (slot >= 1 && slot <= kActionHotkeyCount) {
				int ai = 0; unsigned int m = 0, vk = 0;
				if (sscanf_s(rawValue.c_str(), "%d %u %u", &ai, &m, &vk) == 3) {
					actionHotkeys[slot - 1].actionIndex = ai;
					actionHotkeys[slot - 1].mods = m;
					actionHotkeys[slot - 1].vk = vk;
				}
			}
		}
		else if (key == "Visualizer") visualizerToggle.value = (val > 0.5f);
		else if (key == "ParticleStyle") { particleStyle = (int)val; if (particleStyle < 0 || particleStyle > 3) particleStyle = 0; }
		else if (key == "AccentAnim") { accentAnimMode = (int)val; if (accentAnimMode < 0 || accentAnimMode > 2) accentAnimMode = 0; }
		else if (key == "AnimSpeed") { animSpeedMode = (int)val; if (animSpeedMode < 0 || animSpeedMode > 2) animSpeedMode = 0; ApplyAnimationSpeedMode(); }
		else if (key == "PerfMode") { perfMode = (int)val; if (perfMode < 0 || perfMode > 1) perfMode = 0; perfToggle.value = perfMode != 0; ApplyAnimationSpeedMode(); ApplyPerfTweaks(); }
		else if (key == "MenuFps") { } // removed: fixed idle cap
		else if (key == "Smooth") { aaToggle.value = (val > 0.5f); renderer.SetSmoothRendering(aaToggle.value); }
		else if (key == "BgImageOpacity") { bgImageOpacity.value = Clamp(val, bgImageOpacity.minVal, bgImageOpacity.maxVal); bgImageOpacity.animValue = bgImageOpacity.value; }
		else if (key.rfind("PluginEnabled.", 0) == 0) {
			if (pluginListDirty)
				RefreshPluginList();

			std::wstring pluginKey = Utf8ToWide(key.substr(14));
			for (PluginEntry& plugin : pluginEntries) {
				if (_wcsicmp(plugin.key.c_str(), pluginKey.c_str()) == 0) {
					plugin.enabled.value = (val > 0.5f);
					plugin.enabled.animT = plugin.enabled.value ? 1.0f : 0.0f;
					break;
				}
			}
		}
		else if (key.rfind("PluginOption.", 0) == 0) {
			if (pluginListDirty)
				RefreshPluginList();

			std::string optionPath = key.substr(13);
			size_t sep = optionPath.rfind('.');
			if (sep != std::string::npos) {
				std::wstring pluginKey = Utf8ToWide(optionPath.substr(0, sep));
				std::string optionKey = optionPath.substr(sep + 1);
				for (PluginEntry& plugin : pluginEntries) {
					if (_wcsicmp(plugin.key.c_str(), pluginKey.c_str()) == 0) {
						for (auto& option : plugin.options) {
							if (option.key == optionKey) {
								if (option.kind == PluginEntry::PluginOption::ToggleOption) {
									option.toggle.value = (val > 0.5f);
									option.toggle.animT = option.toggle.value ? 1.0f : 0.0f;
								}
								else {
									option.slider.value = Clamp(val, option.slider.minVal, option.slider.maxVal);
									option.slider.animValue = option.slider.value;
								}
								break;
							}
						}
						break;
					}
				}
			}
		}
	}
	f.close();

	if (!displayTargets.empty()) {
		int resolved = -1;
		if (hasLoadedDisplayRect) {
			for (int i = 0; i < (int)displayTargets.size(); i++) {
				const DisplayTarget& dt = displayTargets[i];
				if (fabsf(dt.x - loadedDisplayX) < 0.5f &&
				    fabsf(dt.y - loadedDisplayY) < 0.5f &&
				    fabsf(dt.width  - loadedDisplayW) < 0.5f &&
				    fabsf(dt.height - loadedDisplayH) < 0.5f) {
					resolved = i;
					break;
				}
			}
		}
		if (resolved < 0 && !loadedDisplayLabel.empty()) {
			for (int i = 0; i < (int)displayTargets.size(); i++) {
				if (displayTargets[i].label == loadedDisplayLabel) {
					resolved = i;
					break;
				}
			}
		}
		if (resolved < 0 && loadedDisplayIndex >= 0 &&
		                    loadedDisplayIndex < (int)displayTargets.size()) {
			resolved = loadedDisplayIndex;
		}
		if (resolved >= 0)
			selectedDisplayTarget = resolved;
	}

	ClampScreenArea();
	area.aspectRatio.value = Clamp(area.aspectRatio.value, area.aspectRatio.minVal, area.aspectRatio.maxVal);
	area.aspectRatio.animValue = area.aspectRatio.value;

	if (!loadingFromFile && !area.customValues.value)
		CenterScreenArea();

	if (!loadingFromFile)
		ApplyAspectLock(false);
	ApplyDpiScale();
	if (hasLoadedAccent)
		Theme::Custom::SetAccent(loadedAccentR, loadedAccentG, loadedAccentB);
	accentPicker.SetRGB(Theme::Custom::AccentR, Theme::Custom::AccentG, Theme::Custom::AccentB);
	if (IsDefaultPluginRepoOwner(pluginRepoOwner))
		pluginRepoOwner.clear();

	{
		wchar_t hexBuf[16];
		swprintf_s(hexBuf, L"#%02X%02X%02X",
			(int)(Theme::Custom::AccentR * 255),
			(int)(Theme::Custom::AccentG * 255),
			(int)(Theme::Custom::AccentB * 255));
		wcscpy_s(hexColorInput.buffer, hexBuf);
		hexColorInput.cursor = (int)wcslen(hexBuf);
	}
	wcscpy_s(pluginRepoOwnerInput.buffer, pluginRepoOwner.c_str());
	pluginRepoOwnerInput.cursor = (int)pluginRepoOwner.length();
	wcscpy_s(pluginRepoNameInput.buffer, pluginRepoName.c_str());
	pluginRepoNameInput.cursor = (int)pluginRepoName.length();
	wcscpy_s(pluginRepoRefInput.buffer, pluginRepoRef.c_str());
	pluginRepoRefInput.cursor = (int)pluginRepoRef.length();
	SyncLoadedControlVisuals();

	RegisterConfigHotkeys();
	InstallActionHotkeyHook();
	CheckVMultiModeSelected();


	// shared config: pull the background image from its trusted URL if the file is missing
	if (!bgImageUrl.empty() && (bgImagePath.empty() || GetFileAttributesW(bgImagePath.c_str()) == INVALID_FILE_ATTRIBUTES))
		StartBgUrlDownload(bgImageUrl);
}

void AetherApp::DrawPluginFilterControls(float cx, float& y, float cw, float hw, float filterRightX, bool filterSingleColumn, bool& filterChanged) {
	if (pluginListDirty)
		RefreshPluginList();

	SectionHeader sec;
	float gap = 8.0f;
	float btnW = (cw - gap * 4.0f) / 5.0f;
	installPluginBtn.Layout(cx, y, btnW, 28, L"Install DLL", false);
	if (installPluginBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		InstallPluginWithDialog();
		UpdatePluginCatalogInstallState();
	}
	installPluginBtn.Draw(renderer);

	installLuaPluginBtn.Layout(cx + (btnW + gap), y, btnW, 28, L"Install Lua", false);
	if (installLuaPluginBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		InstallLuaPluginWithDialog();
		UpdatePluginCatalogInstallState();
	}
	installLuaPluginBtn.Draw(renderer);

	installSourcePluginBtn.Layout(cx + (btnW + gap) * 2.0f, y, btnW, 28, L"Build Source", false);
	if (installSourcePluginBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		InstallPluginSourceWithDialog();
		UpdatePluginCatalogInstallState();
	}
	installSourcePluginBtn.Draw(renderer);

	reloadPluginBtn.Layout(cx + (btnW + gap) * 3.0f, y, btnW, 28, L"Reload", false);
	if (reloadPluginBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		if (!driver.isConnected)
			StartDriverService();
		if (driver.isConnected)
			driver.SendCommand("PluginReload");
		RefreshPluginList();
		SendPluginSettings();
		UpdatePluginCatalogInstallState();
		if (driver.isConnected)
			driver.SendCommand("PluginList");
	}
	reloadPluginBtn.Draw(renderer);

	listPluginBtn.Layout(cx + (btnW + gap) * 4.0f, y, btnW, 28, L"List", false);
	if (listPluginBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		RefreshPluginList();
		selectedCatalogIndex = 0;
		RefreshPluginCatalog();
		pluginManagerOpen = true;
	}
	listPluginBtn.Draw(renderer);
	y += 42;

	renderer.DrawText(pluginListStatus.c_str(), cx, y, cw, 20, Theme::TextMuted(), renderer.pFontSmall);
	y += 24;

	if (pluginEntries.empty()) {
		renderer.FillRoundedRect(cx, y, cw, 30, 6, Theme::BgElevated());
		renderer.DrawRoundedRect(cx, y, cw, 30, 6, Theme::BorderSubtle());
		renderer.DrawText(L"No native Aether DLL filters installed", cx + 10, y, cw - 20, 30, Theme::TextMuted(), renderer.pFontSmall);
		y += 40;
		return;
	}

	for (size_t i = 0; i < pluginEntries.size(); ++i) {
		PluginEntry& plugin = pluginEntries[i];
		sec.Layout(cx, y, cw, plugin.name.c_str());
		y += sec.Draw(renderer);

		plugin.enabled.y = y;
		plugin.enabled.x = cx;
		plugin.enabled.label = L"Enabled";
		if (plugin.enabled.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			if (!driver.isConnected)
				StartDriverService();
			if (driver.isConnected) {
				SendPluginEnable(i);
				if (plugin.enabled.value)
					SendPluginOptions(i);
			}
			filterChanged = true;
			AutoSaveConfig();
		}
		plugin.enabled.Draw(renderer);
		renderer.DrawText(plugin.dllName.c_str(), cx + cw * 0.55f, y, cw * 0.43f, Theme::Size::ToggleHeight, Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignRight);
		y += 30;

		if (!plugin.description.empty()) {
			renderer.DrawText(plugin.description.c_str(), cx, y, cw, 34, Theme::TextMuted(), renderer.pFontSmall);
			y += 36;
		}

		if (plugin.enabled.value && !plugin.options.empty()) {
			int sliderCol = 0;
			for (size_t optionIndex = 0; optionIndex < plugin.options.size(); ++optionIndex) {
				PluginEntry::PluginOption& option = plugin.options[optionIndex];
				if (option.kind == PluginEntry::PluginOption::ToggleOption) {
					if (sliderCol == 1) y += 50;
					sliderCol = 0;
					option.toggle.x = cx;
					option.toggle.y = y;
					option.toggle.label = option.label.c_str();
					if (option.toggle.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
						if (!driver.isConnected)
							StartDriverService();
						SendPluginOption(i, option);
						filterChanged = true;
						AutoSaveConfig();
					}
					option.toggle.Draw(renderer);
					y += 34;
				}
				else {
					bool leftCol = (sliderCol == 0);
					float colX = filterSingleColumn ? cx : (leftCol ? cx : filterRightX);
					float colW = filterSingleColumn ? cw : hw;
					option.slider.x = colX;
					option.slider.y = y;
					option.slider.width = colW;
					option.slider.label = option.label.c_str();
					option.slider.format = option.format.empty() ? L"%.2f" : option.format.c_str();
					if (option.slider.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) {
						if (!driver.isConnected)
							StartDriverService();
						SendPluginOption(i, option);
						filterChanged = true;
						AutoSaveConfig();
					}
					option.slider.Draw(renderer);
					if (filterSingleColumn || !leftCol)
						y += 50;
					sliderCol = filterSingleColumn ? 0 : (leftCol ? 1 : 0);
				}
			}
			if (sliderCol == 1)
				y += 50;
		}
		else if (plugin.enabled.value) {
			renderer.DrawText(L"This plugin exposes no editable Aether metadata yet.", cx, y, cw, 20, Theme::TextMuted(), renderer.pFontSmall);
			y += 28;
		}

		y += 10;
	}
}

void AetherApp::DrawPluginSourceModal() {
	float overlayW = Theme::Runtime::WindowWidth;
	float overlayH = Theme::Runtime::WindowHeight;
	renderer.FillRect(0, 0, overlayW, overlayH, D2D1::ColorF(0, 0, 0, 0.55f));

	float w = std::min(460.0f, overlayW - 40.0f);
	float h = 250.0f;
	float x = (overlayW - w) * 0.5f;
	float y = (overlayH - h) * 0.5f;
	renderer.FillRoundedRect(x, y, w, h, 8, Theme::BgSurface());
	renderer.DrawRoundedRect(x, y, w, h, 8, Theme::BorderAccent());
	renderer.DrawText(L"Switch Repository Source", x + 18, y + 12, w - 36, 28, Theme::TextPrimary(), renderer.pFontBody);

	float inputX = x + 18;
	float inputW = w - 36;
	pluginRepoOwnerInput.x = inputX; pluginRepoOwnerInput.y = y + 54; pluginRepoOwnerInput.width = inputW;
	pluginRepoOwnerInput.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime);
	pluginRepoOwnerInput.Draw(renderer);
	pluginRepoNameInput.x = inputX; pluginRepoNameInput.y = y + 104; pluginRepoNameInput.width = inputW;
	pluginRepoNameInput.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime);
	pluginRepoNameInput.Draw(renderer);
	pluginRepoRefInput.x = inputX; pluginRepoRefInput.y = y + 154; pluginRepoRefInput.width = inputW;
	pluginRepoRefInput.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime);
	pluginRepoRefInput.Draw(renderer);

	float btnW = 120.0f;
	pluginManagerCancelSourceBtn.Layout(x + w - btnW * 2.0f - 28.0f, y + h - 42.0f, btnW, 28, L"Cancel", false);
	if (pluginManagerCancelSourceBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		pluginSourceEditorOpen = false;
	}
	pluginManagerCancelSourceBtn.Draw(renderer);
	pluginManagerApplySourceBtn.Layout(x + w - btnW - 18.0f, y + h - 42.0f, btnW, 28, L"Apply", true);
	if (pluginManagerApplySourceBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		pluginRepoOwner = pluginRepoOwnerInput.buffer;
		pluginRepoName = pluginRepoNameInput.buffer[0] ? pluginRepoNameInput.buffer : AETHERGUI_GITHUB_REPO;
		pluginRepoRef = pluginRepoRefInput.buffer[0] ? pluginRepoRefInput.buffer : L"main";
		pluginSourceEditorOpen = false;
		RefreshPluginCatalog();
	}
	pluginManagerApplySourceBtn.Draw(renderer);
}

void AetherApp::DrawBgUrlModal() {
	float overlayW = Theme::Runtime::WindowWidth;
	float overlayH = Theme::Runtime::WindowHeight;
	renderer.FillRect(0, 0, overlayW, overlayH, D2D1::ColorF(0, 0, 0, 0.55f));

	float w = std::min(470.0f, overlayW - 40.0f);
	float h = 288.0f;
	float x = (overlayW - w) * 0.5f;
	float y = (overlayH - h) * 0.5f;
	renderer.FillRoundedRect(x, y, w, h, 8, Theme::BgSurface());
	renderer.DrawRoundedRect(x, y, w, h, 8, Theme::BorderAccent());
	renderer.DrawText(L"Background from URL", x + 18, y + 12, w - 36, 28, Theme::TextPrimary(), renderer.pFontBody);
	renderer.DrawText(L"Direct image link, for example https://i.ibb.co/xxxx/name.png", x + 18, y + 40, w - 36, 16, Theme::TextMuted(), renderer.pFontSmall);
	renderer.DrawText(L"To get it: right-click the picture in your browser and pick 'Open image in new tab' - the address there is the raw link.", x + 18, y + 58, w - 36, 30, Theme::TextMuted(), renderer.pFontSmall);
	renderer.DrawText(L"Supported: imgur.com, imgbb.com, discord.com (direct PNG/JPEG/GIF links)", x + 18, y + 88, w - 36, 16, Theme::TextAccent(), renderer.pFontSmall);

	bgUrlInput.x = x + 18;
	bgUrlInput.y = y + 112;
	bgUrlInput.width = w - 36;
	if (!bgUrlBusy.load())
		bgUrlInput.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime);
	bgUrlInput.Draw(renderer);

	if (!bgUrlStatus.empty())
		renderer.DrawText(bgUrlStatus.c_str(), x + 18, y + 148, w - 36, 44,
			bgUrlStatusIsError ? Theme::Error() : Theme::TextMuted(), renderer.pFontSmall);

	float btnW = 120.0f;
	bgUrlCancelBtn.Layout(x + w - btnW * 2.0f - 28.0f, y + h - 42.0f, btnW, 28, L"Cancel", false);
	if (bgUrlCancelBtn.Update(mouseX, mouseY, mouseClicked, deltaTime))
		bgUrlModalOpen = false;
	bgUrlCancelBtn.Draw(renderer);
	bgUrlOkBtn.Layout(x + w - btnW - 18.0f, y + h - 42.0f, btnW, 28, bgUrlBusy.load() ? L"..." : L"Download", true);
	if (bgUrlOkBtn.Update(mouseX, mouseY, mouseClicked, deltaTime) && !bgUrlBusy.load()) {
		std::wstring url = bgUrlInput.buffer;
		if (url.empty())
			bgUrlModalOpen = false;
		else
			StartBgUrlDownload(url);
	}
	bgUrlOkBtn.Draw(renderer);
}

bool AetherApp::CheckVCRedist() {
	missingRuntimeNames.clear();
	static const wchar_t* dlls[] = {
	L"MSVCP140.dll",
	L"VCRUNTIME140.dll",
	L"VCRUNTIME140_1.dll"
	};
	for (const wchar_t* d : dlls) {
		HMODULE h = LoadLibraryW(d);
		if (h) { FreeLibrary(h); continue; }
		if (!missingRuntimeNames.empty()) missingRuntimeNames += L", ";
		missingRuntimeNames += d;
	}
	return missingRuntimeNames.empty();
}

void AetherApp::CheckVMultiModeSelected() {
	if (!vmultiCheckDone || vmultiInstalled) return;
	if (outputMode.selected != 2 && outputMode.selected != 3) return;
	vmultiMissingModeName = (outputMode.selected == 3) ? L"Raw Absolute" : L"Windows Ink";
	vmultiMissingModalOpen = true;
}

void AetherApp::DrawVMultiMissingModal() {
	float overlayW = Theme::Runtime::WindowWidth;
	float overlayH = Theme::Runtime::WindowHeight;
	renderer.FillRect(0, 0, overlayW, overlayH, D2D1::ColorF(0, 0, 0, 0.55f));

	float w = std::min(540.0f, overlayW - 36.0f);
	float h = 240.0f;
	float x = (overlayW - w) * 0.5f;
	float y = (overlayH - h) * 0.5f;

	renderer.FillRoundedRect(x, y, w, h, 12, Theme::BgSurface());
	renderer.DrawRoundedRect(x, y, w, h, 12, Theme::Warning(), 1.4f);

	D2D1_COLOR_F glow = Theme::Warning();
	glow.a = 0.18f;
	renderer.FillCircle(x + 54, y + 54, 28, glow);
	renderer.DrawText(L"\xE7BA", x + 42, y + 40, 24, 28, Theme::Warning(), renderer.pFontIcon, Renderer::AlignCenter);

	renderer.DrawText(L"VMulti driver required", x + 92, y + 24, w - 116, 28, Theme::TextPrimary(), renderer.pFontBody);

	wchar_t bodyBuf[320];
	swprintf_s(bodyBuf,
		L"%s mode requires the VMulti driver, which is not installed on this system. Without it the mode falls back to Absolute. Click Download to get the VMulti installer, then restart the driver after installing.",
		vmultiMissingModeName.c_str());
	renderer.DrawText(bodyBuf, x + 92, y + 56, w - 116, 90, Theme::TextMuted(), renderer.pFontSmall);

	float btnY = y + h - 50;
	vmultiMissingLaterBtn.Layout(x + w - 250, btnY, 100, 30, L"Ignore", false);
	if (vmultiMissingLaterBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		vmultiMissingModalOpen = false;
	}
	vmultiMissingLaterBtn.Draw(renderer);

	vmultiMissingOpenBtn.Layout(x + w - 140, btnY, 122, 30, L"Download", true);
	if (vmultiMissingOpenBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		OpenExternalUrl(L"https://github.com/silentlag/AetherGUI/tree/main/driver_vmulti");
	}
	vmultiMissingOpenBtn.Draw(renderer);
}

void AetherApp::DrawRuntimeMissingModal() {
	float overlayW = Theme::Runtime::WindowWidth;
	float overlayH = Theme::Runtime::WindowHeight;
	renderer.FillRect(0, 0, overlayW, overlayH, D2D1::ColorF(0, 0, 0, 0.55f));

	float w = std::min(540.0f, overlayW - 36.0f);
	float h = 280.0f;
	float x = (overlayW - w) * 0.5f;
	float y = (overlayH - h) * 0.5f;

	renderer.FillRoundedRect(x, y, w, h, 12, Theme::BgSurface());
	renderer.DrawRoundedRect(x, y, w, h, 12, Theme::Error(), 1.4f);

	D2D1_COLOR_F glow = Theme::Error();
	glow.a = 0.18f;
	renderer.FillCircle(x + 54, y + 54, 28, glow);
	renderer.DrawText(L"\xE7BA", x + 42, y + 40, 24, 28, Theme::Error(), renderer.pFontIcon, Renderer::AlignCenter);

	renderer.DrawText(L"Missing Visual C++ runtime libraries", x + 92, y + 24, w - 116, 28, Theme::TextPrimary(), renderer.pFontBody);
	renderer.DrawText(L"AetherService needs the Visual C++ 2015-2022 Redistributable (x64) to run. Without it the driver will crash on launch. Click Download to grab the all-in-one pack from TechPowerUp and install it.",
	x + 92, y + 56, w - 116, 70, Theme::TextMuted(), renderer.pFontSmall);

	renderer.FillRoundedRect(x + 18, y + 140, w - 36, 56, 8, Theme::BgElevated());
	renderer.DrawRoundedRect(x + 18, y + 140, w - 36, 56, 8, Theme::BorderSubtle());
	renderer.DrawText(L"Missing DLLs", x + 34, y + 150, 140, 18, Theme::TextMuted(), renderer.pFontSmall);
	renderer.DrawText(missingRuntimeNames.empty() ? L"(unknown)" : missingRuntimeNames.c_str(), x + 34, y + 170, w - 68, 18, Theme::Error(), renderer.pFontSmall, Renderer::AlignLeft);

	float btnY = y + h - 50;
	runtimeMissingLaterBtn.Layout(x + w - 250, btnY, 100, 30, L"Ignore", false);
	if (runtimeMissingLaterBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		runtimeMissingModalOpen = false;
	}
	runtimeMissingLaterBtn.Draw(renderer);

	runtimeMissingOpenBtn.Layout(x + w - 140, btnY, 122, 30, L"Download", true);
	if (runtimeMissingOpenBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		OpenExternalUrl(L"https://www.techpowerup.com/download/visual-c-redistributable-runtime-package-all-in-one/");
	}
	runtimeMissingOpenBtn.Draw(renderer);
}

void AetherApp::DrawUpdateModal() {
	float overlayW = Theme::Runtime::WindowWidth;
	float overlayH = Theme::Runtime::WindowHeight;
	renderer.FillRect(0, 0, overlayW, overlayH, D2D1::ColorF(0, 0, 0, 0.52f));

	float w = std::min(520.0f, overlayW - 36.0f);
	float h = 260.0f;
	float x = (overlayW - w) * 0.5f;
	float y = (overlayH - h) * 0.5f;

	renderer.FillRoundedRect(x, y, w, h, 12, Theme::BgSurface());
	renderer.DrawRoundedRect(x, y, w, h, 12, Theme::BorderAccent(), 1.2f);

	D2D1_COLOR_F glow = Theme::AccentGlow();
	glow.a = 0.16f;
	renderer.FillCircle(x + 54, y + 54, 28, glow);
	renderer.FillCircle(x + 54, y + 54, 18, Theme::AccentDim());
	renderer.DrawText(L"\xE895", x + 42, y + 40, 24, 28, Theme::AccentPrimary(), renderer.pFontIcon, Renderer::AlignCenter);

	renderer.DrawText(L"AetherGUI update available", x + 92, y + 24, w - 116, 28, Theme::TextPrimary(), renderer.pFontBody);
	renderer.DrawText(L"A new GitHub release was found. You can open the release page now or continue using the current version.",
		x + 92, y + 56, w - 116, 46, Theme::TextMuted(), renderer.pFontSmall);

	renderer.FillRoundedRect(x + 18, y + 120, w - 36, 70, 8, Theme::BgElevated());
	renderer.DrawRoundedRect(x + 18, y + 120, w - 36, 70, 8, Theme::BorderSubtle());
	renderer.DrawText(L"Current", x + 34, y + 132, 120, 20, Theme::TextMuted(), renderer.pFontSmall);
	renderer.DrawText(updateCurrentVersion.empty() ? L"unknown" : updateCurrentVersion.c_str(), x + 160, y + 132, w - 200, 20, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);
	renderer.DrawText(L"Latest", x + 34, y + 160, 120, 20, Theme::TextMuted(), renderer.pFontSmall);
	renderer.DrawText(updateLatestTag.empty() ? L"unknown" : updateLatestTag.c_str(), x + 160, y + 160, w - 200, 20, Theme::AccentPrimary(), renderer.pFontSmall, Renderer::AlignRight);

	float btnY = y + h - 48;
	updateLaterBtn.Layout(x + w - 250, btnY, 100, 30, L"Later", false);
	if (updateLaterBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		updateModalOpen = false;
	}
	updateLaterBtn.Draw(renderer);

	updateOpenBtn.Layout(x + w - 140, btnY, 122, 30, L"Open Release", true);
	if (updateOpenBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		OpenExternalUrl(updateReleaseUrl);
		updateModalOpen = false;
	}
	updateOpenBtn.Draw(renderer);
}

void AetherApp::DrawPluginManagerModal() {
	float overlayW = Theme::Runtime::WindowWidth;
	float overlayH = Theme::Runtime::WindowHeight;
	renderer.FillRect(0, 0, overlayW, overlayH, D2D1::ColorF(0, 0, 0, 0.50f));

	float w = std::min(960.0f, overlayW - 36.0f);
	float h = std::min(650.0f, overlayH - 54.0f);
	float x = (overlayW - w) * 0.5f;
	float y = (overlayH - h) * 0.5f;
	renderer.FillRoundedRect(x, y, w, h, 8, Theme::BgSurface());
	renderer.DrawRoundedRect(x, y, w, h, 8, Theme::BorderAccent());

	renderer.DrawText(L"Plugin Manager", x + 18, y + 12, 200, 28, Theme::TextPrimary(), renderer.pFontBody);
	renderer.FillRoundedRect(x + 18, y + 46, 142, 30, 6, Theme::AccentPrimary());
	renderer.DrawText(L"Aether Filters", x + 18, y + 46, 142, 30, D2D1::ColorF(0xFFFFFF), renderer.pFontSmall, Renderer::AlignCenter);
	pluginManagerTab = 0;

	std::wstring sourceFolder = L"Plugins";
	std::wstring sourceOwnerDisplay = GetSourceCatalogOwner(pluginRepoOwner);
	std::wstring sourceNameDisplay = GetSourceCatalogName(pluginRepoOwner, pluginRepoName);
	std::wstring sourceRefDisplay = GetSourceCatalogRef(pluginRepoOwner, pluginRepoName, pluginRepoRef);
	std::wstring source = sourceOwnerDisplay + L"/" + sourceNameDisplay + L" / " + sourceFolder + L" @ " + sourceRefDisplay;
	renderer.DrawText(source.c_str(), x + 174, y + 49, w - 360, 24, Theme::TextMuted(), renderer.pFontSmall);

	pluginManagerSourceBtn.Layout(x + w - 366, y + 12, 108, 28, L"Source", false);
	if (pluginManagerSourceBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		std::wstring visibleOwner = IsDefaultPluginRepoOwner(pluginRepoOwner) ? L"" : pluginRepoOwner;
		std::wstring visibleName = GetSourceCatalogName(pluginRepoOwner, pluginRepoName);
		std::wstring visibleRef = GetSourceCatalogRef(pluginRepoOwner, pluginRepoName, pluginRepoRef);
		wcscpy_s(pluginRepoOwnerInput.buffer, visibleOwner.c_str());
		pluginRepoOwnerInput.cursor = (int)visibleOwner.length();
		wcscpy_s(pluginRepoNameInput.buffer, visibleName.c_str());
		pluginRepoNameInput.cursor = (int)visibleName.length();
		wcscpy_s(pluginRepoRefInput.buffer, visibleRef.c_str());
		pluginRepoRefInput.cursor = (int)visibleRef.length();
		pluginSourceEditorOpen = true;
	}
	pluginManagerSourceBtn.Draw(renderer);
	pluginManagerRefreshBtn.Layout(x + w - 250, y + 12, 108, 28, L"Refresh", false);
	if (pluginManagerRefreshBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		RefreshPluginCatalog();
	}
	pluginManagerRefreshBtn.Draw(renderer);
	pluginManagerCloseBtn.Layout(x + w - 134, y + 12, 116, 28, L"Close", false);
	if (pluginManagerCloseBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		pluginManagerOpen = false;
	}
	pluginManagerCloseBtn.Draw(renderer);

	float listX = x + 14;
	float listY = y + 88;
	float listW = 280;
	float listH = h - 148;
	float detailX = listX + listW + 12;
	float detailW = w - listW - 40;
	float listBodyY = listY + 34.0f;
	float listBodyH = std::max(0.0f, listH - 52.0f);
	ClampPluginCatalogScroll();
	if (mouseClicked && PointInRect(mouseX, mouseY, x + 14.0f, listY, w - 28.0f, listH)) {
		isPluginCatalogDragScrolling = true;
		pluginCatalogDragStartY = mouseY;
		pluginCatalogDragStartOffset = pluginCatalogScrollY;
	}

	if (false) {
		if (pluginListDirty)
			RefreshPluginList();
		if (selectedPluginIndex >= (int)pluginEntries.size())
			selectedPluginIndex = (int)pluginEntries.size() - 1;
		if (selectedPluginIndex < 0)
			selectedPluginIndex = 0;

		renderer.FillRoundedRect(listX, listY, listW, listH, 6, Theme::BgDeep());
		renderer.DrawRoundedRect(listX, listY, listW, listH, 6, Theme::BorderSubtle());
		renderer.DrawText(L"Installed Filters", listX + 10, listY + 8, listW - 20, 20, Theme::TextSecondary(), renderer.pFontSmall);
		renderer.FillRoundedRect(detailX, listY, detailW, listH, 6, Theme::BgDeep());
		renderer.DrawRoundedRect(detailX, listY, detailW, listH, 6, Theme::BorderSubtle());

		float rowY = listY + 34;
		if (pluginEntries.empty()) {
			renderer.DrawText(L"No native Aether filters installed yet.", listX + 10, rowY, listW - 20, 44, Theme::TextMuted(), renderer.pFontSmall);
			renderer.DrawText(L"Install a DLL or build a C++ source folder to add a filter.", detailX + 14, listY + 18, detailW - 28, 36, Theme::TextMuted(), renderer.pFontSmall);
		}
		else {
			int visibleRows = (int)((listH - 42) / 30.0f);
			for (int i = 0; i < (int)pluginEntries.size() && i < visibleRows; ++i) {
				PluginEntry& plugin = pluginEntries[i];
				float ry = rowY + i * 30.0f;
				bool selected = i == selectedPluginIndex;
				bool hovered = PointInRect(mouseX, mouseY, listX + 6, ry, listW - 12, 26);
				renderer.FillRoundedRect(listX + 6, ry, listW - 12, 26, 5, selected ? Theme::AccentDim() : (hovered ? Theme::BgHover() : Theme::BgElevated()));
				if (selected)
					renderer.DrawRoundedRect(listX + 6, ry, listW - 12, 26, 5, Theme::BorderAccent());
				renderer.DrawText(plugin.name.c_str(), listX + 14, ry, listW - 64, 26, Theme::TextPrimary(), renderer.pFontSmall);
				renderer.DrawText(plugin.enabled.value ? L"ON" : L"OFF", listX + listW - 54, ry, 42, 26,
					plugin.enabled.value ? Theme::Success() : Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignRight);
				if (hovered && mouseClicked)
					selectedPluginIndex = i;
			}

			PluginEntry& plugin = pluginEntries[selectedPluginIndex];
			float dy = listY + 14;
			renderer.DrawText(plugin.name.c_str(), detailX + 14, dy, detailW - 28, 26, Theme::TextPrimary(), renderer.pFontBody);
			dy += 40;
			renderer.DrawText(L"DLL", detailX + 14, dy, 120, 22, Theme::TextMuted(), renderer.pFontSmall);
			renderer.DrawText(plugin.dllName.c_str(), detailX + 150, dy, detailW - 170, 22, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);
			dy += 34;
			renderer.DrawText(L"Key", detailX + 14, dy, 120, 22, Theme::TextMuted(), renderer.pFontSmall);
			renderer.DrawText(plugin.key.c_str(), detailX + 150, dy, detailW - 170, 22, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);
			dy += 34;
			renderer.DrawText(L"Description", detailX + 14, dy, 120, 22, Theme::TextMuted(), renderer.pFontSmall);
			renderer.DrawText(plugin.description.c_str(), detailX + 150, dy, detailW - 170, 54, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);
			dy += 68;
			renderer.DrawText(L"Controls", detailX + 14, dy, 120, 22, Theme::TextMuted(), renderer.pFontSmall);
			renderer.DrawText(std::to_wstring(plugin.options.size()).c_str(), detailX + 150, dy, detailW - 170, 22, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);

			pluginManagerDeleteBtn.Layout(detailX + detailW - 124, y + h - 46, 112, 30, L"Uninstall", false);
			if (pluginManagerDeleteBtn.Update(mouseX, mouseY, mouseClicked, deltaTime))
				DeleteInstalledPlugin((size_t)selectedPluginIndex);
			pluginManagerDeleteBtn.Draw(renderer);
		}

		pluginManagerInstallBtn.Layout(x + 14, y + h - 46, 112, 30, L"Install DLL", true);
		if (pluginManagerInstallBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			InstallPluginWithDialog();
			UpdatePluginCatalogInstallState();
		}
		pluginManagerInstallBtn.Draw(renderer);
		pluginManagerInstallSourceBtn.Layout(x + 134, y + h - 46, 128, 30, L"Build Source", false);
		if (pluginManagerInstallSourceBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			InstallPluginSourceWithDialog();
			UpdatePluginCatalogInstallState();
		}
		pluginManagerInstallSourceBtn.Draw(renderer);
		renderer.DrawText(pluginListStatus.c_str(), x + 274, y + h - 46, w - 566, 30, Theme::TextMuted(), renderer.pFontSmall);
		return;
	}

	renderer.FillRoundedRect(listX, listY, listW, listH, 6, Theme::BgDeep());
	renderer.DrawRoundedRect(listX, listY, listW, listH, 6, Theme::BorderSubtle());
	renderer.DrawText(L"Aether Filters", listX + 10, listY + 8, listW - 20, 20, Theme::TextSecondary(), renderer.pFontSmall);

	if (pluginCatalogAnimT < 1.0f) {
		pluginCatalogAnimT += deltaTime * 7.5f;
		if (pluginCatalogAnimT > 1.0f) pluginCatalogAnimT = 1.0f;
	}
	float catalogEase = 1.0f - (1.0f - pluginCatalogAnimT) * (1.0f - pluginCatalogAnimT);
	float catalogSlideX = (1.0f - catalogEase) * 24.0f * (float)pluginCatalogAnimDirection;
	float catalogAlpha = catalogEase;

	float rowY = listBodyY;
	if (pluginCatalogEntries.empty()) {
		renderer.DrawText(pluginCatalogStatus.c_str(), listX + 10, rowY, listW - 20, 44, Theme::TextMuted(), renderer.pFontSmall);
	}
	else {
		float rowH = 30.0f;
		int firstIndex = (int)(pluginCatalogScrollY / rowH);
		float rowOffset = pluginCatalogScrollY - firstIndex * rowH;
		int visibleRows = (int)(listBodyH / rowH) + 2;
		for (int row = 0; row < visibleRows; ++row) {
			int i = firstIndex + row;
			if (i < 0 || i >= (int)pluginCatalogEntries.size())
				break;
			auto& entry = pluginCatalogEntries[i];
			float ry = rowY + row * rowH - rowOffset;
			if (ry < listBodyY || ry + 26.0f > listBodyY + listBodyH)
				continue;
			float rowDelay = std::min(1.0f, (float)row * 0.045f);
			float rowT = Clamp((pluginCatalogAnimT - rowDelay) / 0.72f, 0.0f, 1.0f);
			float rowEase = 1.0f - (1.0f - rowT) * (1.0f - rowT);
			float rowX = listX + 6 + catalogSlideX * (1.0f - rowEase);
			bool selected = i == selectedCatalogIndex;
			bool hovered = PointInRect(mouseX, mouseY, listX + 6, ry, listW - 12, 26);
			D2D1_COLOR_F rowBg = selected ? Theme::AccentDim() : (hovered ? Theme::BgHover() : Theme::BgElevated());
			rowBg.a *= catalogAlpha * (0.45f + rowEase * 0.55f);
			renderer.FillRoundedRect(rowX, ry, listW - 12, 26, 5, rowBg);
			if (selected) {
				D2D1_COLOR_F border = Theme::BorderAccent();
				border.a *= catalogAlpha;
				renderer.DrawRoundedRect(rowX, ry, listW - 12, 26, 5, border);
			}
			D2D1_COLOR_F nameColor = Theme::TextPrimary();
			nameColor.a *= catalogAlpha * rowEase;
			renderer.DrawText(entry.name.c_str(), rowX + 8, ry, listW - 64, 26, nameColor, renderer.pFontSmall);
			D2D1_COLOR_F stateColor = entry.installed ? Theme::Success() : (entry.sourcePort ? Theme::AccentPrimary() : Theme::TextMuted());
			stateColor.a *= catalogAlpha * rowEase;
			renderer.DrawText(entry.installed ? (entry.needsUpdate ? L"UPD" : L"ON") : (entry.sourcePort ? L"SRC" : L"TODO"), listX + listW - 54, ry, 42, 26,
				stateColor, renderer.pFontSmall, Renderer::AlignRight);
			if (hovered && mouseClicked)
				selectedCatalogIndex = i;
		}

		float contentH = (float)pluginCatalogEntries.size() * rowH + 8.0f;
		if (contentH > listBodyH + 1.0f) {
			float trackX = listX + listW - 7.0f;
			float trackY = listBodyY;
			float trackH = listBodyH;
			float thumbH = std::max(24.0f, trackH * (listBodyH / contentH));
			float maxScroll = contentH - listBodyH;
			float thumbY = trackY + (trackH - thumbH) * (maxScroll > 0.0f ? pluginCatalogScrollY / maxScroll : 0.0f);
			D2D1_COLOR_F trackCol = Theme::BorderSubtle();
			trackCol.a = 0.18f;
			renderer.FillRoundedRect(trackX, trackY, 4.0f, trackH, 2.0f, trackCol);
			D2D1_COLOR_F thumbCol = isPluginCatalogDragScrolling ? Theme::AccentPrimary() : Theme::TextMuted();
			thumbCol.a = isPluginCatalogDragScrolling ? 0.65f : 0.35f;
			renderer.FillRoundedRect(trackX, thumbY, 4.0f, thumbH, 2.0f, thumbCol);
		}
	}

	renderer.FillRoundedRect(detailX, listY, detailW, listH, 6, Theme::BgDeep());
	renderer.DrawRoundedRect(detailX, listY, detailW, listH, 6, Theme::BorderSubtle());
	if (!pluginCatalogEntries.empty() && selectedCatalogIndex >= 0 && selectedCatalogIndex < (int)pluginCatalogEntries.size()) {
		PluginCatalogEntry& entry = pluginCatalogEntries[selectedCatalogIndex];
		float dy = listY + 14;
		renderer.DrawText(entry.name.c_str(), detailX + 14, dy, detailW - 28, 26, Theme::TextPrimary(), renderer.pFontBody);
		dy += 40;
		renderer.DrawText(L"Owner", detailX + 14, dy, 120, 22, Theme::TextMuted(), renderer.pFontSmall);
		renderer.DrawText(entry.owner.c_str(), detailX + 150, dy, detailW - 170, 22, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);
		dy += 34;
		renderer.DrawText(L"Description", detailX + 14, dy, 120, 22, Theme::TextMuted(), renderer.pFontSmall);
		renderer.DrawText(entry.description.c_str(), detailX + 150, dy, detailW - 170, 54, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);
		dy += 68;
		renderer.DrawText(L"Driver Version", detailX + 14, dy, 160, 22, Theme::TextMuted(), renderer.pFontSmall);
		renderer.DrawText(entry.driverVersion.c_str(), detailX + 180, dy, detailW - 200, 22, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);
		dy += 34;
		renderer.DrawText(L"Plugin Version", detailX + 14, dy, 160, 22, Theme::TextMuted(), renderer.pFontSmall);
		renderer.DrawText(entry.version.c_str(), detailX + 180, dy, detailW - 200, 22, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);
		dy += 34;
		renderer.DrawText(L"License", detailX + 14, dy, 160, 22, Theme::TextMuted(), renderer.pFontSmall);
		renderer.DrawText(entry.license.c_str(), detailX + 180, dy, detailW - 200, 22, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignRight);
		dy += 36;
		renderer.DrawText(L"Source Code Repository", detailX + 14, dy, 220, 28, Theme::TextMuted(), renderer.pFontSmall);
		pluginManagerSourceCodeBtn.Layout(detailX + detailW - 170, dy, 156, 28, L"Source Code", false);
		if (pluginManagerSourceCodeBtn.Update(mouseX, mouseY, mouseClicked, deltaTime))
			OpenExternalUrl(entry.repositoryUrl);
		pluginManagerSourceCodeBtn.Draw(renderer);
		dy += 42;
		renderer.DrawText(L"Wiki", detailX + 14, dy, 220, 28, Theme::TextMuted(), renderer.pFontSmall);
		pluginManagerWikiBtn.Layout(detailX + detailW - 170, dy, 156, 28, L"Wiki", false);
		if (pluginManagerWikiBtn.Update(mouseX, mouseY, mouseClicked, deltaTime))
			OpenExternalUrl(entry.wikiUrl);
		pluginManagerWikiBtn.Draw(renderer);
		dy += 42;
		const wchar_t* state = entry.installed
			? (entry.needsUpdate ? L"Installed, but repository source differs. Reinstall will rebuild and replace it." : L"Installed")
			: (entry.sourcePort ? L"Ready to download, build, and install" : L"Local/manual entry. Use Install DLL or Build Source.");
		renderer.DrawText(state, detailX + 14, dy, detailW - 28, 26,
			entry.installed ? (entry.needsUpdate ? Theme::Warning() : Theme::Success()) : (entry.sourcePort ? Theme::AccentPrimary() : Theme::Warning()), renderer.pFontSmall);

		if ((!entry.installed || entry.needsUpdate) && entry.sourcePort) {
			pluginManagerInstallRepoBtn.Layout(detailX + detailW - 124, y + h - 46, 112, 30, entry.installed ? L"Reinstall" : L"Install", true);
			if (pluginManagerInstallRepoBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
				InstallRepositoryPlugin(entry);
			}
			pluginManagerInstallRepoBtn.Draw(renderer);
		}
		else if (entry.installed) {
			pluginManagerDeleteBtn.Layout(detailX + detailW - 124, y + h - 46, 112, 30, L"Uninstall", false);
			if (pluginManagerDeleteBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
				std::wstring entryIdentity = entry.name + L" " + Utf8ToWide(entry.sourcePath);
				for (size_t i = 0; i < pluginEntries.size(); ++i) {
					std::wstring pluginIdentity = pluginEntries[i].key + L" " + pluginEntries[i].name + L" " + pluginEntries[i].dllName;
					if (CatalogNamesMatch(pluginIdentity, entryIdentity)) {
						DeleteInstalledPlugin(i);
						break;
					}
				}
				RefreshPluginCatalog();
			}
			pluginManagerDeleteBtn.Draw(renderer);
		}
	}
	else {
		renderer.DrawText(L"Press Refresh to load plugins from the selected GitHub repository.", detailX + 14, listY + 18, detailW - 28, 32, Theme::TextMuted(), renderer.pFontSmall);
	}

	pluginManagerInstallBtn.Layout(x + 14, y + h - 46, 112, 30, L"Install DLL", true);
	if (pluginManagerInstallBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		InstallPluginWithDialog();
	}
	pluginManagerInstallBtn.Draw(renderer);
	pluginManagerInstallSourceBtn.Layout(x + 134, y + h - 46, 128, 30, L"Build Source", false);
	if (pluginManagerInstallSourceBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		InstallPluginSourceWithDialog();
	}
	pluginManagerInstallSourceBtn.Draw(renderer);
	renderer.DrawText(pluginCatalogStatus.c_str(), x + 274, y + h - 46, w - 560, 30, Theme::TextMuted(), renderer.pFontSmall);
}
void AetherApp::DrawFilterPanel() {
	bool filterChanged = false;
	float cx = Theme::Size::SidebarWidth + Theme::Size::Padding;
	float cw = std::max(220.0f, Theme::Runtime::WindowWidth - Theme::Size::SidebarWidth - Theme::Size::Padding * 2);
	bool filterSingleColumn = cw < 640.0f;
	float filterGap = filterSingleColumn ? 0.0f : 16.0f;
	float hw = filterSingleColumn ? cw : (cw - filterGap) * 0.5f;
	float filterRightX = filterSingleColumn ? cx : cx + hw + filterGap;
	float yStart = Theme::Size::HeaderHeight + Theme::Size::Padding;
	float y = yStart - filterScrollY;

	SectionHeader sec;
	Slider* filterSliders[] = {
		&filters.smoothingLatency, &filters.smoothingInterval,
		&filters.noiseBuffer, &filters.noiseThreshold, &filters.noiseIterations,
		&filters.reconStrength, &filters.reconSmooth, &filters.reconReverseEma,
		&filters.predictionStrength, &filters.predictionSharpness,
		&filters.temporalPrediction, &filters.temporalSmoothing, &filters.temporalReverseEma, &filters.temporalFollow,
		&filters.jitterStabRadius, &filters.jitterStabRelease,
		&filters.pressureExponent, &filters.pressureMin, &filters.pressureMax,
		&aether.stabilizerStability, &aether.stabilizerSensitivity,
		&aether.snappingInner, &aether.snappingOuter,
		&overclockHz, &penRateLimitHz,
	};
	for (Slider* slider : filterSliders) {
		slider->width = hw;
	}

	
	sec.Layout(cx, y, cw, L"SMOOTHING"); y += sec.Draw(renderer);
	filters.smoothingEnabled.y = y; filters.smoothingEnabled.x = cx;
	filterChanged |= filters.smoothingEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime); filters.smoothingEnabled.Draw(renderer); y += 30;
	if (filters.smoothingEnabled.value) {
		
		filters.smoothingLatency.y = y; filters.smoothingLatency.x = cx; filters.smoothingLatency.width = hw;
		if (filters.smoothingLatency.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) {
			
			float iv = filters.smoothingLatency.value * 0.5f;
			if (iv < 1.0f) iv = 1.0f;
			if (iv > 16.0f) iv = 16.0f;
			filters.smoothingInterval.value = iv;
			filterChanged = true;
		}
		filters.smoothingLatency.Draw(renderer);
		y += 48;
	}

	
	filters.antichatterEnabled.y = y; filters.antichatterEnabled.x = cx;
	filterChanged |= filters.antichatterEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
	filters.antichatterEnabled.Draw(renderer); y += 30;
	if (filters.antichatterEnabled.value) {
		filters.antichatterStrength.y = y; filters.antichatterStrength.x = cx; filters.antichatterStrength.width = hw;
		filterChanged |= filters.antichatterStrength.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.antichatterStrength.Draw(renderer);
		if (filterSingleColumn) y += 48;
		filters.antichatterMultiplier.y = y; filters.antichatterMultiplier.x = filterRightX; filters.antichatterMultiplier.width = hw;
		filterChanged |= filters.antichatterMultiplier.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.antichatterMultiplier.Draw(renderer);
		y += 48;
	}

	
	sec.Layout(cx, y, cw, L"NOISE REDUCTION"); y += sec.Draw(renderer);
	filters.noiseEnabled.y = y; filters.noiseEnabled.x = cx;
	filterChanged |= filters.noiseEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime); filters.noiseEnabled.Draw(renderer); y += 30;
	if (filters.noiseEnabled.value) {
		filters.noiseBuffer.y = y; filters.noiseBuffer.x = cx;
		filterChanged |= filters.noiseBuffer.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.noiseBuffer.Draw(renderer);
		if (filterSingleColumn) y += 48;
		filters.noiseThreshold.y = y; filters.noiseThreshold.x = filterRightX;
		filterChanged |= filters.noiseThreshold.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.noiseThreshold.Draw(renderer);
		y += 48;
		filters.noiseIterations.y = y; filters.noiseIterations.x = cx;
		filterChanged |= filters.noiseIterations.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.noiseIterations.Draw(renderer);
		y += 48;
	}

	
	sec.Layout(cx, y, cw, L"RECONSTRUCTOR"); y += sec.Draw(renderer);
	filters.reconstructorEnabled.y = y; filters.reconstructorEnabled.x = cx;
	{
		bool reconToggled = filters.reconstructorEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
		filterChanged |= reconToggled;
		if (reconToggled && filters.reconstructorEnabled.value && filters.temporalEnabled.value)
			filters.temporalEnabled.value = false;
	}
	filters.reconstructorEnabled.Draw(renderer); y += 30;
	if (filters.reconstructorEnabled.value) {
		renderer.FillRoundedRect(cx, y, cw, 24, 6, D2D1::ColorF(0.85f, 0.2f, 0.2f, 0.10f));
		renderer.DrawRoundedRect(cx, y, cw, 24, 6, D2D1::ColorF(0.85f, 0.2f, 0.2f, 0.25f));
		renderer.DrawText(L"\xE7BA", cx + 8, y, 16, 24, Theme::Error(), renderer.pFontIcon, Renderer::AlignCenter);
		renderer.DrawText(L"High values may cause instability.",
			cx + 28, y, cw - 36, 24, Theme::Error(), renderer.pFontSmall);
		y += 30;
		float warnW = cw;
		bool warnHover = PointInRect(mouseX, mouseY, cx, y, warnW, 24);
		renderer.FillRoundedRect(cx, y, warnW, 24, 6, D2D1::ColorF(0.95f, 0.6f, 0.1f, warnHover ? 0.18f : 0.10f));
		renderer.DrawRoundedRect(cx, y, warnW, 24, 6, D2D1::ColorF(0.95f, 0.6f, 0.1f, warnHover ? 0.45f : 0.25f));
		renderer.DrawText(L"\xE7BA", cx + 8, y, 16, 24, Theme::Warning(), renderer.pFontIcon, Renderer::AlignCenter);
		renderer.DrawText(L"Combining this filter with others may be forbidden on private servers.",
			cx + 28, y, warnW - 36, 24, Theme::Warning(), renderer.pFontSmall);
		if (warnHover) Tooltip::ShowFor(cx, y, warnW, 24, mouseX, mouseY,
			L"Use at your own risk. Combining this filter with prediction or smoothing may be detected as cheating on private servers (e.g. osu! bancho). Use responsibly.",
			deltaTime);
		y += 30;
		filters.reconStrength.y = y; filters.reconStrength.x = cx; filters.reconStrength.width = hw;
		filterChanged |= filters.reconStrength.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.reconStrength.Draw(renderer);
		filters.reconSmooth.y = y; filters.reconSmooth.x = filterRightX; filters.reconSmooth.width = hw;
		filterChanged |= filters.reconSmooth.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.reconSmooth.Draw(renderer);
		y += 48;
		filters.reconReverseEma.y = y; filters.reconReverseEma.x = cx; filters.reconReverseEma.width = hw;
		filterChanged |= filters.reconReverseEma.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.reconReverseEma.Draw(renderer);
		y += 48;
	}

	
	sec.Layout(cx, y, cw, L"TEMPORAL RESAMPLER"); y += sec.Draw(renderer);
	filters.temporalEnabled.y = y; filters.temporalEnabled.x = cx;
	{
		bool temporalToggled = filters.temporalEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
		filterChanged |= temporalToggled;
		if (temporalToggled && filters.temporalEnabled.value && filters.reconstructorEnabled.value)
			filters.reconstructorEnabled.value = false;
	}
	filters.temporalEnabled.Draw(renderer); y += 30;
	if (filters.temporalEnabled.value) {
		filters.temporalPrediction.y = y; filters.temporalPrediction.x = cx;
		filterChanged |= filters.temporalPrediction.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.temporalPrediction.Draw(renderer);
		if (filterSingleColumn) y += 48;
		filters.temporalSmoothing.y = y; filters.temporalSmoothing.x = filterRightX;
		filterChanged |= filters.temporalSmoothing.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.temporalSmoothing.Draw(renderer);
		y += 48;
		filters.temporalReverseEma.y = y; filters.temporalReverseEma.x = cx;
		filterChanged |= filters.temporalReverseEma.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.temporalReverseEma.Draw(renderer);
		if (filterSingleColumn) y += 48;
		filters.temporalFollow.y = y; filters.temporalFollow.x = filterRightX;
		filterChanged |= filters.temporalFollow.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.temporalFollow.Draw(renderer);
		y += 48;
	}

	
	sec.Layout(cx, y, cw, L"PREDICTION"); y += sec.Draw(renderer);
	filters.predictionEnabled.y = y; filters.predictionEnabled.x = cx;
	filterChanged |= filters.predictionEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
	filters.predictionEnabled.Draw(renderer); y += 30;
	if (filters.predictionEnabled.value) {
		renderer.FillRoundedRect(cx, y, cw, 24, 6, D2D1::ColorF(0.85f, 0.2f, 0.2f, 0.10f));
		renderer.DrawRoundedRect(cx, y, cw, 24, 6, D2D1::ColorF(0.85f, 0.2f, 0.2f, 0.25f));
		renderer.DrawText(L"\xE7BA", cx + 8, y, 16, 24, Theme::Error(), renderer.pFontIcon, Renderer::AlignCenter);
		renderer.DrawText(L"High values cause overshoot and instability.",
			cx + 28, y, cw - 36, 24, Theme::Error(), renderer.pFontSmall);
		y += 30;
		float warnW = cw;
		bool warnHover = PointInRect(mouseX, mouseY, cx, y, warnW, 24);
		renderer.FillRoundedRect(cx, y, warnW, 24, 6, D2D1::ColorF(0.95f, 0.6f, 0.1f, warnHover ? 0.18f : 0.10f));
		renderer.DrawRoundedRect(cx, y, warnW, 24, 6, D2D1::ColorF(0.95f, 0.6f, 0.1f, warnHover ? 0.45f : 0.25f));
		renderer.DrawText(L"\xE7BA", cx + 8, y, 16, 24, Theme::Warning(), renderer.pFontIcon, Renderer::AlignCenter);
		renderer.DrawText(L"Combining prediction with smoothing/resamplers may be risky.",
			cx + 28, y, warnW - 36, 24, Theme::Warning(), renderer.pFontSmall);
		if (warnHover) Tooltip::ShowFor(cx, y, warnW, 24, mouseX, mouseY,
			L"Use at your own risk. Stacking prediction with Reconstructor, Temporal Resampler, or Smoothing compounds and may be detected as cheating on private servers (e.g. osu! bancho). Use responsibly.",
			deltaTime);
		y += 30;
		filters.predictionStrength.y = y; filters.predictionStrength.x = cx; filters.predictionStrength.width = hw;
		filterChanged |= filters.predictionStrength.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.predictionStrength.Draw(renderer);
		filters.predictionSharpness.y = y; filters.predictionSharpness.x = filterRightX; filters.predictionSharpness.width = hw;
		filterChanged |= filters.predictionSharpness.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.predictionSharpness.Draw(renderer);
		y += 48;
	}

	
	sec.Layout(cx, y, cw, L"JITTER STABILIZER"); y += sec.Draw(renderer);
	filters.jitterStabEnabled.y = y; filters.jitterStabEnabled.x = cx;
	filterChanged |= filters.jitterStabEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
	filters.jitterStabEnabled.Draw(renderer); y += 30;
	if (filters.jitterStabEnabled.value) {
		renderer.DrawText(L"Holds the cursor still while the pen rests. Releases instantly on movement \u2014 no added lag.",
			cx, y, cw, 30, Theme::TextMuted(), renderer.pFontSmall);
		y += 32;
		filters.jitterStabRadius.y = y; filters.jitterStabRadius.x = cx;
		filterChanged |= filters.jitterStabRadius.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.jitterStabRadius.Draw(renderer);
		if (filterSingleColumn) y += 48;
		filters.jitterStabRelease.y = y; filters.jitterStabRelease.x = filterRightX;
		filterChanged |= filters.jitterStabRelease.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.jitterStabRelease.Draw(renderer);
		y += 48;
	}

	
	if (false) {
	sec.Layout(cx, y, cw, L"PRESSURE CURVE"); y += sec.Draw(renderer);
	filters.pressureCurveEnabled.y = y; filters.pressureCurveEnabled.x = cx;
	filterChanged |= filters.pressureCurveEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
	filters.pressureCurveEnabled.Draw(renderer); y += 30;
	if (filters.pressureCurveEnabled.value) {
		filters.pressureExponent.y = y; filters.pressureExponent.x = cx;
		filterChanged |= filters.pressureExponent.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.pressureExponent.Draw(renderer);
		if (filterSingleColumn) y += 48;
		filters.pressureMin.y = y; filters.pressureMin.x = filterRightX;
		filterChanged |= filters.pressureMin.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.pressureMin.Draw(renderer);
		y += 48;
		filters.pressureMax.y = y; filters.pressureMax.x = cx;
		filterChanged |= filters.pressureMax.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.pressureMax.Draw(renderer);
		y += 48;
	}
	}

	
	sec.Layout(cx, y, cw, L"AETHER SMOOTH"); y += sec.Draw(renderer);
	aether.enabled.y = y; aether.enabled.x = cx;
	filterChanged |= aether.enabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
	aether.enabled.Draw(renderer); y += 30;
	if (aether.enabled.value) {
		aether.stabilizerEnabled.y = y; aether.stabilizerEnabled.x = cx;
		filterChanged |= aether.stabilizerEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
		aether.stabilizerEnabled.Draw(renderer); y += 30;
		if (aether.stabilizerEnabled.value) {
			aether.stabilizerStability.y = y; aether.stabilizerStability.x = cx;
			filterChanged |= aether.stabilizerStability.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); aether.stabilizerStability.Draw(renderer);
			if (filterSingleColumn) y += 48;
			aether.stabilizerSensitivity.y = y; aether.stabilizerSensitivity.x = filterRightX;
			filterChanged |= aether.stabilizerSensitivity.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); aether.stabilizerSensitivity.Draw(renderer);
			y += 48;
		}
		aether.snappingEnabled.y = y; aether.snappingEnabled.x = cx;
		filterChanged |= aether.snappingEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
		aether.snappingEnabled.Draw(renderer); y += 30;
		if (aether.snappingEnabled.value) {
			aether.snappingInner.y = y; aether.snappingInner.x = cx;
			filterChanged |= aether.snappingInner.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); aether.snappingInner.Draw(renderer);
			if (filterSingleColumn) y += 48;
			aether.snappingOuter.y = y; aether.snappingOuter.x = filterRightX;
			filterChanged |= aether.snappingOuter.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); aether.snappingOuter.Draw(renderer);
			y += 48;
		}
	}


	
	sec.Layout(cx, y, cw, L"PLUGINS"); y += sec.Draw(renderer);
	DrawPluginFilterControls(cx, y, cw, hw, filterRightX, filterSingleColumn, filterChanged);

	
	sec.Layout(cx, y, cw, L"OUTPUT RATE"); y += sec.Draw(renderer);

	rateMode.selected = penRateLimitEnabled.value ? 2 : (overclockEnabled.value ? 1 : 0);
	rateMode.x = cx; rateMode.y = y;
	float rateBtnW = (cw < 360) ? (cw - 12) / 3.0f : 110.0f;
	if (rateMode.Update(mouseX, mouseY, mouseClicked, deltaTime, rateBtnW) >= 0) {
		overclockEnabled.value   = (rateMode.selected == 1);
		penRateLimitEnabled.value = (rateMode.selected == 2);
		filterChanged = true;
	}
	rateMode.Draw(renderer, rateBtnW);
	y += 34;

	if (rateMode.selected == 1) {
		overclockHz.y = y; overclockHz.x = cx; overclockHz.width = hw;
		if (overclockHz.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) filterChanged = true;
		overclockHz.Draw(renderer);
		y += 42;

		DrawOverclockInfo(cx, y, cw);
		y += 96;
	}
	else if (rateMode.selected == 2) {
		penRateLimitHz.y = y; penRateLimitHz.x = cx; penRateLimitHz.width = hw;
		if (penRateLimitHz.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) filterChanged = true;
		penRateLimitHz.Draw(renderer);
		y += 42;

		renderer.DrawText(
			L"Rate Limit only lowers the report rate. For a slow tablet that needs a higher rate, switch to Interpolation.",
			cx, y, cw, 32, Theme::TextMuted(), renderer.pFontSmall);
		y += 36;
	}

	if (filterChanged) {
		ApplyAllSettings();
		ClampScrollOffsets();
	}

	filterContentH = (y + filterScrollY) - yStart + 64;
}


int AetherApp::ConsoleHitTest(float x, float y) {
	if (consoleLayoutCount <= 0 || x < consoleRectX || x > consoleRectX + consoleRectW) return -1;
	if (y < consoleRectY || y > consoleRectY + consoleRectH) return -1;
	auto lines = driver.GetLogLines();
	if ((int)lines.size() != consoleLayoutCount || consoleLineH.size() != lines.size()) return -1;
	float totalH = 0;
	for (float hh : consoleLineH) totalH += hh;
	float viewportH = consoleRectH - 16;
	if (viewportH < 1) viewportH = 1;
	float maxScroll = totalH - viewportH;
	if (maxScroll < 0) maxScroll = 0;
	float off = consoleScrollY;
	if (off > maxScroll) off = maxScroll;
	if (off < 0) off = 0;
	float contentY = (y - (consoleRectY + 8)) + (totalH - off - viewportH);
	float acc = 0;
	for (int i = 0; i < (int)lines.size(); i++) {
		if (contentY < acc + consoleLineH[i]) return i;
		acc += consoleLineH[i];
	}
	return (int)lines.size() - 1;
}

void AetherApp::CopyConsoleSelectionToClipboard() {
	if (consoleSelStart < 0 || consoleSelEnd < 0 || !hWnd) return;
	auto lines = driver.GetLogLines();
	int a2 = consoleSelStart < consoleSelEnd ? consoleSelStart : consoleSelEnd;
	int b = consoleSelStart < consoleSelEnd ? consoleSelEnd : consoleSelStart;
	if (a2 < 0 || b >= (int)lines.size()) return;
	std::wstring text;
	for (int i = a2; i <= b; i++) {
		text.append(lines[i].begin(), lines[i].end());
		if (i < b) text += L"\r\n";
	}
	if (!OpenClipboard(hWnd)) return;
	EmptyClipboard();
	HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
	if (g) {
		wchar_t* p = (wchar_t*)GlobalLock(g);
		if (p) {
			wmemcpy(p, text.c_str(), text.size() + 1);
			GlobalUnlock(g);
			SetClipboardData(CF_UNICODETEXT, g);
		}
	}
	CloseClipboard();
}

void AetherApp::DrawConsolePanel() {
	float cx = Theme::Size::SidebarWidth + Theme::Size::Padding;
	float cw = Theme::Runtime::WindowWidth - Theme::Size::SidebarWidth - Theme::Size::Padding * 2;
	float y = Theme::Size::HeaderHeight + Theme::Size::Padding;
	float inputH = 36;
	float consoleH = Theme::Runtime::WindowHeight - y - 50 - inputH;

	renderer.FillRoundedRect(cx, y, cw, consoleH, Theme::Size::CornerRadius, Theme::BgElevated());
	renderer.DrawRoundedRect(cx, y, cw, consoleH, Theme::Size::CornerRadius, Theme::BorderSubtle());

	// wrapped-height layout: recompute only when width or line count changes
	auto lines = driver.GetLogLines();
	float lineH = 16;
	float textW = cw - 24;
	if ((int)lines.size() != consoleLayoutCount || textW != consoleLayoutW) {
		consoleLineH.assign(lines.size(), lineH);
		for (size_t li = 0; li < lines.size(); li++) {
			std::wstring wl(lines[li].begin(), lines[li].end());
			float mw = 0, mh = 0;
			if (renderer.MeasureText(wl.c_str(), renderer.pFontMono, textW, &mw, &mh) && mh > lineH)
				consoleLineH[li] = mh + 2; // small gap so wrapped blocks do not touch
		}
		consoleLayoutCount = (int)lines.size();
		consoleLayoutW = textW;
	}
	consoleRectX = cx; consoleRectY = y; consoleRectW = cw; consoleRectH = consoleH;
	float totalH = 0;
	for (float hh : consoleLineH) totalH += hh;
	float viewportH = consoleH - 16;
	if (viewportH < 1) viewportH = 1;
	float maxScroll = totalH - viewportH;
	if (maxScroll < 0) maxScroll = 0;
	if (consoleScrollY > maxScroll) consoleScrollY = maxScroll;
	if (consoleScrollY < 0) consoleScrollY = 0;
	float yTopContent = totalH - consoleScrollY - viewportH;
	float prefix = 0;
	int startIdx = 0;
	for (int i = 0; i < (int)lines.size(); i++) {
		if (prefix + consoleLineH[i] > yTopContent) { startIdx = i; break; }
		prefix += consoleLineH[i];
	}
	float textY = y + 8 + (prefix - yTopContent);
	int selA = consoleSelStart < consoleSelEnd ? consoleSelStart : consoleSelEnd;
	int selB = consoleSelStart < consoleSelEnd ? consoleSelEnd : consoleSelStart;
	renderer.pRT->PushAxisAlignedClip(
		D2D1::RectF(cx, y, cx + cw, y + consoleH), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
	for (int i = startIdx; i < (int)lines.size(); i++) {
		if (textY > y + consoleH - 8) break;
		if (selA >= 0 && i >= selA && i <= selB && i < (int)consoleLineH.size()) {
			D2D1_COLOR_F ac = Theme::AccentPrimary();
			renderer.FillRect(cx + 8, textY, cw - 16, consoleLineH[i],
				D2D1::ColorF(ac.r, ac.g, ac.b, 0.20f));
		}
		std::wstring wline(lines[i].begin(), lines[i].end());
		D2D1_COLOR_F color = Theme::TextSecondary();
		if (lines[i].find("[ERROR]") != std::string::npos) color = Theme::Error();
		else if (lines[i].find("[WARNING]") != std::string::npos) color = Theme::Warning();
		else if (lines[i].find("[STATUS]") != std::string::npos) color = Theme::AccentPrimary();
		renderer.DrawText(wline.c_str(), cx + 12, textY, textW, consoleLineH[i], color, renderer.pFontMono);
		textY += consoleLineH[i];
	}
		renderer.pRT->PopAxisAlignedClip();

	if (lines.empty()) {
		renderer.DrawText(L"No output \x2014 start the driver to see logs here",
			cx + 12, y + consoleH * 0.5f - 10, cw - 24, 20,
			Theme::TextMuted(), renderer.pFontBody, Renderer::AlignCenter);
	}

	float inputY = y + consoleH + 6;
	consoleInput.x = cx; consoleInput.y = inputY; consoleInput.width = cw;
	consoleInput.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime);
	consoleInput.Draw(renderer);
}

void AetherApp::DoctorScanConflicts() {
	doctorConflicts.clear();
	static const wchar_t* names[] = {
		L"WTabletServicePro.exe", L"WTabletServiceCon.exe", L"TabletInputService.exe",
		L"WacomHost.exe", L"PenTablet.exe", L"HuionTablet.exe",
		L"TabletDriver.exe", L"TabletDriverGUI.exe", L"GaomonTablet.exe"
	};
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE) { doctorScanned = true; return; }
	PROCESSENTRY32W pe = {};
	pe.dwSize = sizeof(pe);
	if (Process32FirstW(snap, &pe)) {
		do {
			for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); i++) {
				if (_wcsicmp(pe.szExeFile, names[i]) == 0) {
					bool dup = false;
					for (auto& d : doctorConflicts) if (_wcsicmp(d.c_str(), names[i]) == 0) { dup = true; break; }
					if (!dup) doctorConflicts.push_back(names[i]);
				}
			}
		} while (Process32NextW(snap, &pe));
	}
	CloseHandle(snap);
	doctorScanned = true;
}

void AetherApp::DoctorKillProcess(const std::wstring& name) {
	wchar_t args[256];
	swprintf_s(args, L"/C taskkill /F /IM \"%s\"", name.c_str());
	wchar_t buf[300];
	wcscpy_s(buf, args);
	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi = {};
	bool ok = CreateProcessW(L"C:\\Windows\\System32\\cmd.exe", buf, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi) != 0;
	if (ok) {
		WaitForSingleObject(pi.hProcess, 5000);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
}

#pragma comment(lib, "shell32.lib")

// one-click diagnostics file for bug reports: version, stats, config, log tail
void AetherApp::ExportDiagnostics() {
	PWSTR desktop = nullptr;
	if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop))) {
		doctorExportStatus = L"Desktop folder not found";
		return;
	}
	SYSTEMTIME st; GetLocalTime(&st);
	wchar_t name[64];
	swprintf_s(name, L"aether-diagnostics-%02d-%02d %02d%02d.txt", st.wMonth, st.wDay, st.wHour, st.wMinute);
	std::wstring path = std::wstring(desktop) + L"\\" + name;
	CoTaskMemFree(desktop);

	std::ofstream f(path, std::ios::binary);
	if (!f.is_open()) {
		doctorExportStatus = L"Could not write the file";
		return;
	}

	f << "AetherGUI diagnostics\r\n";
	f << "Version: " << AETHERGUI_VERSION << "\r\n";
	f << "Built: " << __DATE__ << " " << __TIME__ << "\r\n\r\n";

	f << "Service: " << (driver.isConnected.load() ? "running" : "not running") << "\r\n";
	if (driver.isConnected.load()) {
		f << "Tablet: " << driver.GetTabletInfo().name << "\r\n";
		char buf[160];
		sprintf_s(buf, "%.0f Hz, latency: average %.2f ms, usually below %.2f ms, worst spike %.2f ms (%d samples)\r\n",
			driver.penHz.load(), driver.latencyAvgMs.load(), driver.latencyP99Ms.load(),
			driver.latencyMaxMs.load(), driver.latencySamples.load());
		f << buf;
	}
	f << "\r\n";

	std::wstring cfgPath = activeConfigPath.empty() ? GetConfigPath() : activeConfigPath;
	f << "=== Config ===\r\n";
	{
		std::ifstream cf(cfgPath, std::ios::binary);
		if (cf.is_open()) f << cf.rdbuf();
		else f << "(not found)\r\n";
	}
	f << "\r\n\r\n";

	f << "=== Service log tail ===\r\n";
	{
		std::lock_guard<std::mutex> lock(driver.logMutex);
		size_t start = driver.logLines.size() > 200 ? driver.logLines.size() - 200 : 0;
		for (size_t i = start; i < driver.logLines.size(); i++)
			f << driver.logLines[i] << "\r\n";
	}
	f.close();

	doctorExportStatus = std::wstring(L"Saved to Desktop: ") + name;
}

void AetherApp::DrawDoctorPanel() {
	float cx = Theme::Size::SidebarWidth + Theme::Size::Padding;
	float cw = Theme::Runtime::WindowWidth - Theme::Size::SidebarWidth - Theme::Size::Padding * 2;
	float yStart = Theme::Size::HeaderHeight + Theme::Size::Padding;
	float y = yStart - doctorScrollY;
	SectionHeader sec;

	float livePressure = driver.penActive.load() ? Clamp(driver.penPressure.load(), 0.0f, 1.0f) : 0.0f;
	doctorPressureHistory.push_back(livePressure);
	if ((int)doctorPressureHistory.size() > 420)
		doctorPressureHistory.erase(doctorPressureHistory.begin(), doctorPressureHistory.begin() + ((int)doctorPressureHistory.size() - 420));
	if (livePressure > doctorPeakPressure) doctorPeakPressure = livePressure;

	sec.Layout(cx, y, cw, L"DRIVER"); y += sec.Draw(renderer);
	wchar_t buf[256];

	auto statusRow = [&](const wchar_t* label, const wchar_t* value, bool good) {
		renderer.DrawText(label, cx + 4, y, 170, 20, Theme::TextMuted(), renderer.pFontSmall);
		D2D1_COLOR_F col = good ? Theme::Success() : Theme::Warning();
		renderer.FillCircle(cx + 188, y + 10, 3.0f, col);
		D2D1_COLOR_F vcol = good ? Theme::TextSecondary() : Theme::Warning();
		renderer.DrawText(value, cx + 200, y, cw - 210, 20, vcol, renderer.pFontSmall);
		y += 24;
	};

	bool svc = driver.isConnected.load();
	bool tabOk = svc && driver.tabletConnected.load();
	statusRow(L"Service", svc ? L"Running" : L"Not running", svc);
	std::string tabletName = driver.GetTabletInfo().name;
	if (tabletName.empty()) {
		statusRow(L"Tablet", L"-", false);
	} else {
		std::wstring name(tabletName.begin(), tabletName.end());
		swprintf_s(buf, L"%s", name.c_str());
		statusRow(L"Tablet", tabOk ? buf : L"Detected, not connected", tabOk);
	}
	swprintf_s(buf, L"%.0f Hz", driver.penHz.load());
	statusRow(L"Report rate", buf, driver.penHz.load() > 50.0f);
	int latN = driver.latencySamples.load();
	if (latN > 0) {
		swprintf_s(buf, L"Average %.2f ms | Usually below %.2f ms | Worst spike %.2f ms (%d samples)",
			driver.latencyAvgMs.load(), driver.latencyP99Ms.load(), driver.latencyMaxMs.load(), latN);
		statusRow(L"Latency", buf, driver.latencyAvgMs.load() < 8.0f);
	} else {
		statusRow(L"Latency", L"No samples yet", false);
	}
	bool vmultiNeeded = (outputMode.selected == 2 || outputMode.selected == 3);
	statusRow(L"VMulti", vmultiInstalled ? L"Installed" : L"Not installed", !vmultiNeeded || vmultiInstalled);
	if (!vmultiInstalled && vmultiNeeded) {
		renderer.DrawText(L"Only required for Windows Ink and Raw Absolute modes.",
			cx + 4, y, cw - 8, 18, Theme::TextMuted(), renderer.pFontSmall);
		y += 22;
	}
	y += 12;

	// --- input health verdict: turns the raw numbers above into a verdict + fixes ---
	sec.Layout(cx, y, cw, L"INPUT HEALTH"); y += sec.Draw(renderer);
	{
		bool rateOk = driver.penHz.load() >= 100.0f;
		bool latOk = latN > 0 && driver.latencyAvgMs.load() < 8.0f;
		bool spikes = latN > 0 && (driver.latencyP99Ms.load() >= 20.0f || driver.latencyMaxMs.load() >= 50.0f);
		bool vmultiOk = !vmultiNeeded || vmultiInstalled;
		bool conflictsFound = doctorScanned && !doctorConflicts.empty();

		int score = (svc ? 1 : 0) + (tabOk ? 1 : 0) + (rateOk ? 1 : 0)
			+ (latOk ? 1 : 0) + (!spikes ? 1 : 0) + (vmultiOk ? 1 : 0) + (!conflictsFound ? 1 : 0);
		const wchar_t* verdict;
		D2D1_COLOR_F vc;
		if (score >= 6)      { verdict = L"GOOD";   vc = Theme::Success(); }
		else if (score >= 4) { verdict = L"WATCH";  vc = Theme::Warning(); }
		else                 { verdict = L"POOR";   vc = Theme::Error(); }
		// verdict pill, same style as the Conflicting Drivers result row
		renderer.FillRoundedRect(cx + 4, y, cw - 8, 26, 5, D2D1::ColorF(vc.r, vc.g, vc.b, 0.12f));
		if (latN > 0)
			swprintf_s(buf, L"%s  -  average %.2f ms  |  spikes under %.2f ms  |  %.0f Hz  |  %d of 7 checks passed", verdict, driver.latencyAvgMs.load(), driver.latencyP99Ms.load(), driver.penHz.load(), score);
		else
			swprintf_s(buf, L"%s  -  %.0f Hz  |  %d of 7 checks passed (draw on the tablet to measure latency)", verdict, driver.penHz.load(), score);
		renderer.DrawText(buf, cx + 16, y + 4, cw - 28, 18, vc, renderer.pFontSmall);
		y += 30;

		auto advice = [&](const wchar_t* text) {
			renderer.FillCircle(cx + 10, y + 8, 3.0f, Theme::Warning());
			renderer.DrawText(text, cx + 22, y - 1, cw - 30, 20, Theme::TextSecondary(), renderer.pFontSmall);
			y += 24;
		};
		if (!svc) advice(L"Service is not running - press Start Driver.");
		else if (!tabOk) advice(L"Tablet is not connected - open the Area tab and press Connect.");
		if (tabOk && !rateOk) advice(L"Report rate is low - try a rear motherboard USB port and disable USB selective suspend in the power plan.");
		if (latN > 0 && !latOk) advice(L"The filter pipeline adds delay on average - lower the Smoothing / Aether Glide latency values or disable unused timed filters.");
		if (spikes) advice(L"Latency spikes detected - enable Overclock (0.5 ms timer), close background CPU hogs; on laptops switch the power plan to High Performance.");
		if (!vmultiOk) advice(L"VMulti is missing - install it for Windows Ink / Raw Absolute output modes.");
		if (conflictsFound) advice(L"Another tablet driver is running - close or uninstall it (see Conflicting Drivers below).");
		if (outputMode.selected == 1 && driver.wacomDriverMode.load()) advice(L"Relative mode is overridden by the official Wacom driver - close Wacom services or uninstall the Wacom driver (see Conflicting Drivers below).");
		if (score >= 6 && latN > 0) {
			renderer.FillRoundedRect(cx + 4, y, cw - 8, 24, 5, D2D1::ColorF(0.2f, 0.6f, 0.3f, 0.12f));
			renderer.DrawText(L"Pipeline looks healthy - nothing to fix.", cx + 16, y + 3, cw - 24, 18, Theme::Success(), renderer.pFontSmall);
			y += 28;
		}
	}

	sec.Layout(cx, y, cw, L"CONFLICTING DRIVERS"); y += sec.Draw(renderer);
	renderer.DrawText(L"Other tablet drivers (Wacom, Huion, Gaomon, XP-Pen) can grab the device or inject extra cursor input. Kill them if Aether misbehaves.",
		cx + 4, y, cw - 8, 36, Theme::TextMuted(), renderer.pFontSmall);
	y += 40;
	doctorScanBtn.Layout(cx + 4, y, 110, 26, L"Scan", false);
	if (doctorScanBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) DoctorScanConflicts();
	doctorScanBtn.Draw(renderer);
	y += 34;
	if (doctorScanned) {
		if (doctorConflicts.empty()) {
			renderer.FillRoundedRect(cx + 4, y, cw - 8, 24, 5, D2D1::ColorF(0.2f, 0.6f, 0.3f, 0.12f));
			renderer.DrawText(L"No conflicting tablet drivers found.", cx + 16, y, cw - 24, 24, Theme::Success(), renderer.pFontSmall);
			y += 28;
		} else {
			for (size_t i = 0; i < doctorConflicts.size(); i++) {
				const std::wstring& n = doctorConflicts[i];
				renderer.FillRoundedRect(cx + 4, y, cw - 8, 26, 5, Theme::BgElevated());
				renderer.DrawRoundedRect(cx + 4, y, cw - 8, 26, 5, Theme::BorderSubtle());
				renderer.DrawText(n.c_str(), cx + 16, y, cw - 120, 26, Theme::Warning(), renderer.pFontSmall);
				float kbX = cx + cw - 92;
				float kbY = y + 3;
				bool kbHover = PointInRect(mouseX, mouseY, kbX, kbY, 84, 20);
				D2D1_COLOR_F kbBg = kbHover ? Theme::Error() : Theme::BgElevated();
				renderer.FillRoundedRect(kbX, kbY, 84, 20, 4, kbBg);
				renderer.DrawRoundedRect(kbX, kbY, 84, 20, 4, Theme::BorderSubtle());
				renderer.DrawText(L"Kill", kbX, kbY, 84, 20, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignCenter);
				if (kbHover && mouseClicked) DoctorKillProcess(n);
				y += 30;
			}
		}
	}
	y += 12;

	// live pressure graph: the history is collected at the top of this function
	sec.Layout(cx, y, cw, L"LIVE PRESSURE"); y += sec.Draw(renderer);
	{
		float graphH = 90.0f;
		renderer.FillRoundedRect(cx + 4, y, cw - 8, graphH, 5, Theme::BgElevated());
		renderer.DrawRoundedRect(cx + 4, y, cw - 8, graphH, 5, Theme::BorderSubtle());
		int n = (int)doctorPressureHistory.size();
		if (n > 1) {
			float gw = cw - 16.0f, gx = cx + 8.0f;
			for (int i = 1; i < n; i++) {
				float x0 = gx + gw * (float)(i - 1) / 420.0f;
				float x1 = gx + gw * (float)i / 420.0f;
				float y0 = y + graphH - 4.0f - doctorPressureHistory[i - 1] * (graphH - 8.0f);
				float y1 = y + graphH - 4.0f - doctorPressureHistory[i] * (graphH - 8.0f);
				renderer.DrawLine(x0, y0, x1, y1, Theme::AccentPrimary(), 1.5f);
			}
		}
		swprintf_s(buf, L"Peak: %d%%", (int)(doctorPeakPressure * 100.0f + 0.5f));
		renderer.DrawText(buf, cx + 12, y + 6, 150, 18, Theme::TextSecondary(), renderer.pFontSmall);
		renderer.DrawText(L"Draw on the tablet to see pressure", cx + 170, y + graphH - 32, cw - 190, 18, Theme::TextMuted(), renderer.pFontSmall);
		doctorResetBtn.Layout(cx + cw - 110, y + graphH + 6, 100, 24, L"Reset Peak", false);
		if (doctorResetBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			doctorPeakPressure = 0.0f;
			doctorPressureHistory.clear();
		}
		doctorResetBtn.Draw(renderer);
		y += graphH + 40;
	}

	sec.Layout(cx, y, cw, L"JITTER TEST"); y += sec.Draw(renderer);
	renderer.DrawText(L"Rest the pen on the tablet and hold it as still as you can. Five seconds, keep the tip down.",
		cx, y, cw, 32, Theme::TextMuted(), renderer.pFontSmall);
	y += 36;

	if (doctorJitterRunning) {
		doctorJitterElapsed += deltaTime;
		float px = driver.penX.load();
		float py = driver.penY.load();
		DriverBridge::TabletInfo ti = driver.GetTabletInfo();
		float mmX = ti.maxX > 0 ? (ti.width / (float)ti.maxX) : 0.0f;
		float mmY = ti.maxY > 0 ? (ti.height / (float)ti.maxY) : 0.0f;

		doctorJitterX.push_back(px);
		doctorJitterY.push_back(py);

		float dx = (px - doctorJitterX[0]) * mmX;
		float dy = (py - doctorJitterY[0]) * mmY;
		if (sqrtf(dx * dx + dy * dy) > 3.0f) doctorJitterMoved = true;

		if (doctorJitterElapsed >= 5.0f || doctorJitterX.size() > 3000) {
			int n = (int)doctorJitterX.size();
			double sx = 0, sy = 0;
			for (int i = 0; i < n; i++) { sx += doctorJitterX[i]; sy += doctorJitterY[i]; }
			float mx = (float)(sx / n), my = (float)(sy / n);
			float sum = 0, worst = 0, lastD = 0;
			int jumps = 0;
			for (int i = 0; i < n; i++) {
				float ddx = (doctorJitterX[i] - mx) * mmX;
				float ddy = (doctorJitterY[i] - my) * mmY;
				float dist = sqrtf(ddx * ddx + ddy * ddy);
				sum += dist;
				if (dist > worst) worst = dist;
				if (i > 0 && fabsf(dist - lastD) > 0.35f) jumps++;
				lastD = dist;
			}
			doctorJitterAvg = sum / n;
			doctorJitterMax = worst;
			doctorJitterCount = n;
			doctorJitterJumpFrac = n > 1 ? (float)jumps / (n - 1) : 0.0f;
			doctorJitterRunning = false;
		}
	}

	doctorJitterBtn.Layout(cx + 4, y, 150, 26, doctorJitterRunning ? L"Stop" : L"Start test", false);
	if (doctorJitterBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		if (doctorJitterRunning) {
			doctorJitterRunning = false;
		} else {
			doctorJitterRunning = true;
			doctorJitterElapsed = 0;
			doctorJitterX.clear();
			doctorJitterY.clear();
			doctorJitterMoved = false;
			doctorJitterJumpFrac = 0;
			doctorJitterAvg = doctorJitterMax = -1;
			doctorJitterCount = 0;
		}
	}
	doctorJitterBtn.Draw(renderer);

	if (doctorJitterRunning) {
		swprintf_s(buf, L"Recording... %.1fs", doctorJitterElapsed);
		renderer.DrawText(buf, cx + 170, y + 4, cw - 180, 20, Theme::AccentPrimary(), renderer.pFontSmall);
	} else if (doctorJitterAvg >= 0) {
		if (doctorJitterMoved) {
			renderer.DrawText(L"Pen moved too much - hold it still and try again",
				cx + 170, y + 4, cw - 180, 20, Theme::Warning(), renderer.pFontSmall);
		} else {
			bool good = doctorJitterAvg < 0.15f && doctorJitterJumpFrac < 0.01f;
			swprintf_s(buf, L"Drift %.2f mm avg, %.2f mm worst - jumps %.1f%% of %d - %s",
				doctorJitterAvg, doctorJitterMax, doctorJitterJumpFrac * 100.0f, doctorJitterCount,
				good ? L"clean" : L"noisy");
			renderer.DrawText(buf, cx + 170, y + 4, cw - 180, 20, good ? Theme::Success() : Theme::Warning(), renderer.pFontSmall);
		}
	}
	y += 40;

	sec.Layout(cx, y, cw, L"DEBUG TOOLS"); y += sec.Draw(renderer);
	doctorRawBtn.Layout(cx + 4, y, 170, 26, rawReportsOn ? L"Raw reports: on" : L"Raw reports: off", false);
	if (doctorRawBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		rawReportsOn = !rawReportsOn;
		driver.SendCommand(rawReportsOn ? "DebugReports true" : "DebugReports false");
	}
	doctorRawBtn.Draw(renderer);
	renderer.DrawText(L"Dumps every raw tablet report to the console tab",
		cx + 184, y + 5, cw - 200, 20, Theme::TextMuted(), renderer.pFontSmall);
	y += 32;
	doctorExportBtn.Layout(cx + 4, y, 170, 26, L"Export diagnostics", false);
	if (doctorExportBtn.Update(mouseX, mouseY, mouseClicked, deltaTime))
		ExportDiagnostics();
	doctorExportBtn.Draw(renderer);
	renderer.DrawText(doctorExportStatus.empty() ? L"Writes a text file with logs, stats and settings" : doctorExportStatus.c_str(),
		cx + 184, y + 5, cw - 200, 20, Theme::TextMuted(), renderer.pFontSmall);
	y += 32;

	doctorContentH = (y - yStart) + doctorScrollY + 40;
	ClampScrollOffsets();
}

void AetherApp::DrawBrushPanel() {
	float cx = Theme::Size::SidebarWidth + Theme::Size::Padding;
	float cw = Theme::Runtime::WindowWidth - Theme::Size::SidebarWidth - Theme::Size::Padding * 2;
	float yStart = Theme::Size::HeaderHeight + Theme::Size::Padding;
	float y = yStart - brushScrollY;
	bool changed = false;
	SectionHeader sec;

	bool single = cw < 640.0f;
	float gap = 12.0f;
	float hw = single ? cw : (cw - gap) * 0.5f;

	sec.Layout(cx, y, cw, L"PRESSURE CURVE");
	y += sec.Draw(renderer);
	renderer.DrawText(L"Remaps pen pressure with a power (gamma) curve. Exponent < 1 = firmer (full pressure easier), > 1 = softer (needs more force).",
		cx, y, cw, 32, Theme::TextMuted(), renderer.pFontSmall);
	y += 38;

	filters.pressureCurveEnabled.y = y; filters.pressureCurveEnabled.x = cx;
	changed |= filters.pressureCurveEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
	filters.pressureCurveEnabled.Draw(renderer); y += 32;

	if (filters.pressureCurveEnabled.value) {
		float floorW = hw * 0.5f;
		float ceilX = single ? cx : cx + floorW + gap;

		filters.pressureExponent.y = y; filters.pressureExponent.x = cx;
		changed |= filters.pressureExponent.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.pressureExponent.Draw(renderer);
		y += 48;

		filters.pressureMin.width = floorW;
		filters.pressureMin.y = y; filters.pressureMin.x = cx;
		changed |= filters.pressureMin.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.pressureMin.Draw(renderer);
		filters.pressureMax.width = floorW;
		filters.pressureMax.y = y; filters.pressureMax.x = ceilX;
		changed |= filters.pressureMax.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.pressureMax.Draw(renderer);
		y += 56;
	} else {
		y += 8;
	}

	sec.Layout(cx, y, cw, L"LAZY MOUSE");
	y += sec.Draw(renderer);
	renderer.DrawText(L"Pulls the cursor behind the pen with a rope - steady hands, clean lines. Meant for drawing, not for osu!.",
		cx, y, cw, 32, Theme::TextMuted(), renderer.pFontSmall);
	y += 38;

	filters.lazyMouseEnabled.y = y; filters.lazyMouseEnabled.x = cx;
	changed |= filters.lazyMouseEnabled.Update(mouseX, mouseY, mouseClicked, deltaTime);
	filters.lazyMouseEnabled.Draw(renderer); y += 32;

	if (filters.lazyMouseEnabled.value) {
		filters.lazyMouseRadius.y = y; filters.lazyMouseRadius.x = cx; filters.lazyMouseRadius.width = hw;
		changed |= filters.lazyMouseRadius.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.lazyMouseRadius.Draw(renderer);
		filters.lazyMouseSmooth.y = y; filters.lazyMouseSmooth.x = single ? cx : cx + hw + gap; filters.lazyMouseSmooth.width = hw;
		changed |= filters.lazyMouseSmooth.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime); filters.lazyMouseSmooth.Draw(renderer);
		y += 56;
	} else {
		y += 8;
	}

	sec.Layout(cx, y, cw, L"ACTION HOTKEYS");
	y += sec.Draw(renderer);
	renderer.DrawText(L"Bind a key combo to toggle a filter on/off from anywhere. Click the action box to pick a filter, click the key box to capture. Esc clears.",
		cx, y, cw, 32, Theme::TextMuted(), renderer.pFontSmall);
	y += 38;

	float actionW = cw * 0.42f;
	float clearW = 26.0f;
	float keyW = cw - actionW - clearW - 16.0f;
	float keyX = cx + actionW + 8.0f;
	float clearX = keyX + keyW + 4.0f;
	float rowH = 30.0f;
	float rowGap = 6.0f;

	float ddRectY = 0.0f, ddRectH = 0.0f;
	bool ddVisible = false;
	if (openActionDropdown >= 0 && openActionDropdown < kActionHotkeyCount) {
		ddRectY = y + openActionDropdown * (rowH + rowGap) + rowH + 2.0f;
		ddRectH = kActionHotkeyNameCount * 26.0f;
		ddVisible = true;
		if (mouseClicked && PointInRect(mouseX, mouseY, cx, ddRectY, actionW, ddRectH)) {
			ActionHotkey& h = actionHotkeys[openActionDropdown];
			int picked = -1;
			for (int j = 0; j < kActionHotkeyNameCount; ++j) {
				float itemY = ddRectY + j * 26.0f;
				if (PointInRect(mouseX, mouseY, cx, itemY, actionW, 26.0f)) { picked = j; break; }
			}
			if (picked >= 0) {
				h.actionIndex = picked;
				openActionDropdown = -1;
				SendActionHotkeysToDriver();
				AutoSaveConfig();
			}
			mouseClicked = false;
		} else if (mouseClicked && !PointInRect(mouseX, mouseY, cx, ddRectY, actionW, ddRectH)) {
			openActionDropdown = -1;
			mouseClicked = false;
		}
	}

	for (int i = 0; i < kActionHotkeyCount; ++i) {
		ActionHotkey& h = actionHotkeys[i];
		float rowY = y;

		const wchar_t* cur = (h.actionIndex >= 0 && h.actionIndex < kActionHotkeyNameCount)
			? kActionHotkeyNames[h.actionIndex] : L"(none)";

		bool actHover = PointInRect(mouseX, mouseY, cx, rowY, actionW, rowH);
		bool isOpen = (openActionDropdown == i);
		D2D1_COLOR_F actBg = isOpen ? Theme::AccentDim() : (actHover ? Theme::BgHover() : Theme::BgElevated());
		renderer.FillRoundedRect(cx, rowY, actionW, rowH, 5, actBg);
		renderer.DrawRoundedRect(cx, rowY, actionW, rowH, 5, isOpen ? Theme::BorderAccent() : Theme::BorderSubtle());
		renderer.DrawText(cur, cx + 10, rowY, actionW - 26, rowH, Theme::TextPrimary(), renderer.pFontSmall);
		float arrowX = cx + actionW - 20;
		renderer.DrawText(isOpen ? L"\xE70E" : L"\xE70D", arrowX, rowY, 16, rowH,
			Theme::TextMuted(), renderer.pFontIcon, Renderer::AlignCenter);

		bool capturing = (capturingActionHotkey == i);
		std::wstring label = capturing ? L"press keys..." : ActionHotkeyLabel(i);
		bool hasKey = (h.vk != 0);
		bool keyHover = PointInRect(mouseX, mouseY, keyX, rowY, keyW, rowH);
		D2D1_COLOR_F keyBg = capturing ? Theme::AccentPrimary()
			: (keyHover && hasKey ? Theme::AccentPrimary() : (hasKey ? Theme::AccentDim() : Theme::BgElevated()));
		renderer.FillRoundedRect(keyX, rowY, keyW, rowH, 5, keyBg);
		renderer.DrawRoundedRect(keyX, rowY, keyW, rowH, 5,
			(capturing || (keyHover && hasKey)) ? Theme::BorderAccent() : Theme::BorderSubtle());
		renderer.DrawText(label.c_str(), keyX, rowY, keyW, rowH,
			(capturing || (keyHover && hasKey)) ? D2D1::ColorF(0xFFFFFF) : Theme::TextMuted(),
			renderer.pFontSmall, Renderer::AlignCenter);

		bool canClear = hasKey && !capturing;
		bool clrHover = canClear && PointInRect(mouseX, mouseY, clearX, rowY, clearW, rowH);
		D2D1_COLOR_F clrBg = clrHover ? Theme::Error() : Theme::BgElevated();
		clrBg.a = clrHover ? 0.9f : 0.6f;
		renderer.FillRoundedRect(clearX, rowY, clearW, rowH, 5, clrBg);
		renderer.DrawRoundedRect(clearX, rowY, clearW, rowH, 5, Theme::BorderSubtle());
		renderer.DrawText(L"\xE711", clearX, rowY, clearW, rowH,
			D2D1::ColorF(0xFFFFFF), renderer.pFontIcon, Renderer::AlignCenter);

		y += rowH + rowGap;

		if (mouseClicked) {
			if (actHover) {
				openActionDropdown = (openActionDropdown == i) ? -1 : i;
				capturingActionHotkey = -1;
				mouseClicked = false;
				continue;
			}
			if (keyHover) {
				capturingActionHotkey = (capturingActionHotkey == i) ? -1 : i;
				openActionDropdown = -1;
				mouseClicked = false;
				continue;
			}
			if (clrHover) {
				h.vk = 0;
				h.mods = 0;
				openActionDropdown = -1;
				capturingActionHotkey = -1;
				SendActionHotkeysToDriver();
				AutoSaveConfig();
				mouseClicked = false;
				continue;
			}
		}
	}

	sec.Layout(cx, y, cw, L"PRESETS");
	y += sec.Draw(renderer);
	renderer.DrawText(L"A preset stores every setting you see in this app. Save one here, then bind 'Preset 1-3' in Action Hotkeys to apply it from anywhere.",
		cx, y, cw, 32, Theme::TextMuted(), renderer.pFontSmall);
	y += 36;
	for (int i = 0; i < 3; i++) {
		wchar_t pn[32];
		swprintf_s(pn, L"Preset %d", i + 1);
		renderer.FillRoundedRect(cx, y + 3, 3, 24, 1.5f, Theme::AccentPrimary());
		renderer.DrawText(pn, cx + 14, y + 6, 90, 20, Theme::TextPrimary(), renderer.pFontSmall);
		if (!ConfigHasPreset(i + 1))
			MigrateLegacyPreset(i + 1);
		bool saved = ConfigHasPreset(i + 1);
		renderer.DrawText(saved ? L"saved" : L"empty", cx + 108, y + 6, 80, 20, saved ? Theme::Success() : Theme::TextMuted(), renderer.pFontSmall);
		presetLoadBtn[i].Layout(cx + cw - 178, y + 1, 82, 26, L"Load", false);
		if (presetLoadBtn[i].Update(mouseX, mouseY, mouseClicked, deltaTime) && saved) {
			if (LoadPresetFromConfig(i + 1))
				AutoSaveConfig();
		}
		presetLoadBtn[i].Draw(renderer);
		presetSaveBtn[i].Layout(cx + cw - 90, y + 1, 82, 26, L"Save", false);
		if (presetSaveBtn[i].Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			SavePresetIntoConfig(i + 1);
			RefreshConfigFiles();
		}
		presetSaveBtn[i].Draw(renderer);
		y += 32;
	}
	y += 12;

	if (ddVisible && openActionDropdown >= 0 && openActionDropdown < kActionHotkeyCount) {
		if (renderer.pRT) renderer.pRT->PopAxisAlignedClip();
		ActionHotkey& h = actionHotkeys[openActionDropdown];
		D2D1_COLOR_F ddBg = Theme::BgElevated();
		ddBg.a = 0.98f;
		renderer.FillRoundedRect(cx, ddRectY, actionW, ddRectH, 5, ddBg);
		renderer.DrawRoundedRect(cx, ddRectY, actionW, ddRectH, 5, Theme::BorderAccent());
		for (int j = 0; j < kActionHotkeyNameCount; ++j) {
			float itemY = ddRectY + j * 26.0f;
			float itemH = 26.0f;
			bool itemHover = PointInRect(mouseX, mouseY, cx, itemY, actionW, itemH);
			if (itemHover) {
				D2D1_COLOR_F hl = Theme::AccentPrimary(); hl.a = 0.25f;
				renderer.FillRoundedRect(cx + 2, itemY + 1, actionW - 4, itemH - 2, 4, hl);
			}
			bool isSel = (h.actionIndex == j);
			D2D1_COLOR_F tc = isSel ? Theme::AccentPrimary() : (itemHover ? Theme::TextPrimary() : Theme::TextSecondary());
			renderer.DrawText(kActionHotkeyNames[j], cx + 12, itemY, actionW - 20, itemH, tc, renderer.pFontSmall);
		}
		if (renderer.pRT) {
			D2D1_RECT_F clip = D2D1::RectF(
				Theme::Size::SidebarWidth, GetContentAreaTop(),
				Theme::Runtime::WindowWidth, GetContentAreaBottom()
			);
			renderer.pRT->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
		}
	}


	float contentEnd = (y - yStart) + brushScrollY;
	if (ddVisible && openActionDropdown >= 0) {
		float ddBottom = (ddRectY + ddRectH + 8.0f) - yStart + brushScrollY;
		if (ddBottom > contentEnd) contentEnd = ddBottom;
	}
	brushContentH = contentEnd + 64;
	if (changed) {
		ApplyAllSettings();
	}
	ClampScrollOffsets();
}

void AetherApp::DrawAboutPanel() {
	float cx = Theme::Size::SidebarWidth + Theme::Size::Padding;
	float cw = Theme::Runtime::WindowWidth - Theme::Size::SidebarWidth - Theme::Size::Padding * 2;
	float y = Theme::Size::HeaderHeight + Theme::Size::Padding;
	SectionHeader sec;

	aboutAnimT += deltaTime;

	sec.Layout(cx, y, cw, L"ABOUT"); y += sec.Draw(renderer);

	// floating logo: gentle bob + breathing scale
	{
		float size = 76.0f;
		float bob = sinf(aboutAnimT * 1.3f) * 5.0f;
		float pulse = 1.0f + 0.045f * sinf(aboutAnimT * 0.8f);
		float drawSize = size * pulse;
		float lx = cx + (cw - drawSize) * 0.5f;
		float ly = y + 14.0f + bob;

		if (renderer.pLogoBitmap) {
			D2D1_COLOR_F tint = Theme::AccentPrimary();
			tint.r = tint.r * 0.6f + Theme::Base::TextPriR * 0.4f;
			tint.g = tint.g * 0.6f + Theme::Base::TextPriG * 0.4f;
			tint.b = tint.b * 0.6f + Theme::Base::TextPriB * 0.4f;
			tint.a = 1.0f;
			renderer.DrawBitmapTinted(renderer.pLogoBitmap, lx, ly, drawSize, drawSize, tint, 1.0f);
		}
		else {
			D2D1_COLOR_F glyphCol = Theme::AccentPrimary();
			glyphCol.r = glyphCol.r * 0.6f + Theme::Base::TextPriR * 0.4f;
			glyphCol.g = glyphCol.g * 0.6f + Theme::Base::TextPriG * 0.4f;
			glyphCol.b = glyphCol.b * 0.6f + Theme::Base::TextPriB * 0.4f;
			renderer.DrawText(L"\x2726", lx, ly, drawSize, drawSize, glyphCol, renderer.pFontTitle, Renderer::AlignCenter);
		}
		y += size + 52.0f;
	}

	wchar_t buf[200];
	renderer.DrawText(L"AetherGUI", cx + 4, y, cw - 8, 26, Theme::TextPrimary(), renderer.pFontHeading, Renderer::AlignCenter);
	y += 34;
	renderer.DrawText(L"Native C++ tablet driver for Windows. No .NET, no Electron - Win32, Direct2D and low latency all the way down.",
		cx + 4, y, cw - 8, 20, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignCenter);
	y += 32;

	// update check: same GitHub lookup as the startup check, centered row
	{
		float btnW = 170.0f;
		float btnX = cx + (cw - btnW) * 0.5f;
		aboutUpdateBtn.Layout(btnX, y, btnW, 28, L"Check for updates", false);
		if (aboutUpdateBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			aboutUpdateState.store(1);
			HWND hwnd = hWnd;
			std::thread([hwnd, this]() {
				ReleaseInfo latest;
				if (FetchLatestRelease(latest)) {
					if (IsVersionNewer(latest.tag, AETHERGUI_VERSION)) {
						PendingUpdateInfo* info = new PendingUpdateInfo();
						info->latestTag = Utf8ToWide(latest.tag);
						info->currentVersion = AETHERGUI_VERSION_W;
						info->releaseUrl = latest.htmlUrl.empty()
							? std::wstring(AETHERGUI_GITHUB_RELEASES_URL)
							: Utf8ToWide(latest.htmlUrl);
						aboutUpdateState.store(3);
						PostMessageW(hwnd, WM_AETHER_UPDATE_AVAILABLE, 0, reinterpret_cast<LPARAM>(info));
						return;
					}
				}
				aboutUpdateState.store(2);
			}).detach();
		}
		aboutUpdateBtn.Draw(renderer);
		y += 32;

		const wchar_t* updState = L"";
		switch (aboutUpdateState.load()) {
		case 1: updState = L"Checking..."; break;
		case 2: updState = L"You are up to date"; break;
		case 3: updState = L"Update available"; break;
		}
		if (updState[0])
			renderer.DrawText(updState, cx + 4, y, cw - 8, 18, Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignCenter);
		y += 26;
	}

	sec.Layout(cx, y, cw, L"RUNTIME"); y += sec.DrawCentered(renderer);
	auto centerLine = [&](const wchar_t* text, D2D1_COLOR_F col) {
		renderer.DrawText(text, cx + 4, y, cw - 8, 20, col, renderer.pFontSmall, Renderer::AlignCenter);
		y += 22;
	};
	swprintf_s(buf, L"Service: %s   |   VMulti: %s",
		driver.isConnected.load() ? L"running" : L"not running",
		vmultiInstalled ? L"installed" : L"not installed");
	centerLine(buf, Theme::TextSecondary());
	centerLine(L"Script filters: Lua 5.4 embedded   |   Plugins: native API (PLUGIN_API.md)", Theme::TextSecondary());
	y += 6;

	sec.Layout(cx, y, cw, L"CREDITS"); y += sec.DrawCentered(renderer);
	renderer.DrawText(L"Developed by silentlag", cx + 4, y, cw - 8, 20, Theme::TextPrimary(), renderer.pFontSmall, Renderer::AlignCenter);
	y += 26;
renderer.DrawText(L"Licenses and third-party notices: README.md",
		cx + 4, y, cw - 8, 20, Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignCenter);
	y += 26;
}
void AetherApp::DrawStatusBar() {
	float w = Theme::Runtime::WindowWidth;
	float h = 28;
	float y = Theme::Runtime::WindowHeight - h;

	renderer.FillRect(0, y, w, h, Theme::BgSurface());
	renderer.DrawLine(0, y, w, y, Theme::BorderSubtle());

	D2D1_COLOR_F statusColor = (driver.isConnected && driver.tabletConnected.load()) ? Theme::Success() : Theme::TextMuted();
	renderer.FillCircle(18, y + h * 0.5f, 3.0f, statusColor);
	bool tabletOk2 = driver.isConnected && driver.tabletConnected.load();
	const wchar_t* statusText = tabletOk2 ? L"Connected" : (driver.isConnected ? L"No Tablet" : L"Not connected");
	renderer.DrawText(statusText, 28, y, 120, h, statusColor, renderer.pFontSmall);

	if (driver.isConnected) {
		std::string tabletName = driver.GetTabletInfo().name;
		std::wstring name(tabletName.begin(), tabletName.end());
		renderer.DrawText(name.c_str(), 150, y, 240, h, Theme::TextMuted(), renderer.pFontSmall);
	}

	if (w > 560.0f) {
		const wchar_t* modes[] = { L"Absolute", L"Relative", L"Windows Ink", L"Raw Absolute" };
		const int modeCount = (int)(sizeof(modes) / sizeof(modes[0]));
		const wchar_t* mode = modes[(outputMode.selected >= 0 && outputMode.selected < modeCount) ? outputMode.selected : 0];
		renderer.DrawText(L"Mode", w - 330, y, 44, h, Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignRight);
		renderer.DrawText(mode, w - 280, y, 100, h, Theme::TextSecondary(), renderer.pFontSmall, Renderer::AlignLeft);
	}

	if (w > 720.0f) {
		wchar_t hzText[64];
		swprintf_s(hzText, L"%.0f Hz", overclockHz.value);
		renderer.DrawText(L"Interpolation", w - 208, y, 104, h, Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignRight);
		renderer.DrawText(overclockEnabled.value ? hzText : L"off", w - 96, y, 82, h,
			overclockEnabled.value ? Theme::AccentPrimary() : Theme::TextMuted(),
			renderer.pFontSmall, Renderer::AlignLeft);
	}

	UpdateHzMeter();
	if (w > 560.0f && measuredHz > 1.0f) {
		wchar_t hzBuf[32];
		swprintf_s(hzBuf, L"%.0f Hz", measuredHz);
		float penX = (penRateLimitEnabled.value && w > 900.0f) ? (w - 535.0f) : (w - 420.0f);
		renderer.DrawText(L"Pen", penX, y, 30, h, Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignRight);
		D2D1_COLOR_F hzCol = (measuredHz > 200) ? Theme::Success() : (measuredHz > 50) ? Theme::AccentPrimary() : Theme::Warning();
		renderer.DrawText(hzBuf, penX + 35.0f, y, 60, h, hzCol, renderer.pFontSmall, Renderer::AlignLeft);

		if (penRateLimitEnabled.value && w > 900.0f) {
			wchar_t capBuf[40];
			swprintf_s(capBuf, L"Cap %.0f Hz", penRateLimitHz.value);
			D2D1_COLOR_F capColor = Theme::TextMuted();
			if (penRateLimitHz.value <= measuredHz + 1.0f)
				capColor = Theme::AccentSecondary();
			renderer.DrawText(capBuf, penX + 104.0f, y, 105, h, capColor, renderer.pFontSmall, Renderer::AlignLeft);
		}
	}
}

void AetherApp::DrawLiveCursor(float previewX, float previewY, float previewW, float previewH, float fullW, float fullH) {
	if (!driver.penActive.load()) return;

	float px = driver.penX.load();
	float py = driver.penY.load();
	float pressure = driver.penPressure.load();

	float dotX = previewX + (px / fullW) * previewW;
	float dotY = previewY + (py / fullH) * previewH;

	dotX = Clamp(dotX, previewX, previewX + previewW);
	dotY = Clamp(dotY, previewY, previewY + previewH);

	liveCursorPulseT += deltaTime * 3.0f;
	float pulse = 1.0f + 0.15f * sinf(liveCursorPulseT);

	D2D1_COLOR_F glow = Theme::AccentPrimary();
	glow.a = 0.15f + 0.1f * sinf(liveCursorPulseT);
	renderer.FillCircle(dotX, dotY, 8.0f * pulse, glow);

	D2D1_COLOR_F ring = Theme::AccentSecondary();
	ring.a = 0.5f;
	renderer.DrawCircle(dotX, dotY, 5.0f * pulse, ring, 1.0f);

	float dotR = 2.0f + pressure * 2.0f;
	renderer.FillCircle(dotX, dotY, dotR, Theme::AccentPrimary());

	renderer.FillCircle(dotX, dotY, 1.2f, D2D1::ColorF(0xFFFFFF, 0.9f));
}

void AetherApp::DrawInputVisualizer(float x, float y, float w, float h) {
	std::vector<DriverBridge::TrailPoint> points;
	{
		std::lock_guard<std::mutex> lock(driver.trailMutex);
		points = driver.trail;
	}

	if (points.size() < 2) return;

	DriverBridge::TabletInfo ti = driver.GetTabletInfo();
	float fullW = (ti.width > 1.0f) ? ti.width : 152.0f;
	float fullH = (ti.height > 1.0f) ? ti.height : 95.0f;

	int count = (int)points.size();
	int start = (count > 200) ? count - 200 : 0;

	while (start < count && points[start].age > 2.5f) start++;

	int visibleCount = count - start;
	if (visibleCount < 2) return;

	for (int i = start + 1; i < count; i++) {

		if (points[i].age > 2.5f || points[i - 1].age > 2.5f) continue;

		float t = (float)(i - start) / (float)(visibleCount);

		float ageFade = 1.0f - Clamp(points[i].age / 2.5f, 0.0f, 1.0f);

		float x1 = x + (points[i - 1].x / fullW) * w;
		float y1 = y + (points[i - 1].y / fullH) * h;
		float x2 = x + (points[i].x / fullW) * w;
		float y2 = y + (points[i].y / fullH) * h;

		x1 = Clamp(x1, x, x + w); y1 = Clamp(y1, y, y + h);
		x2 = Clamp(x2, x, x + w); y2 = Clamp(y2, y, y + h);

		float alpha = t * 0.6f * ageFade;
		D2D1_COLOR_F col = Theme::AccentPrimary();
		col.a = alpha;

		float lineW = (0.5f + t * 1.5f) * ageFade;
		renderer.DrawLine(x1, y1, x2, y2, col, lineW);
	}

	if (count > 0 && points[count - 1].age < 0.5f) {
		const auto& last = points[count - 1];
		float hx = x + (last.x / fullW) * w;
		float hy = y + (last.y / fullH) * h;
		renderer.FillCircle(hx, hy, 2.5f, Theme::AccentSecondary());
	}
}

void AetherApp::GetThemeSlotColor(Theme::ThemeData& t, int slot, float& r, float& g, float& b) {
	switch (slot) {
	case 0: r = t.bgDeep[0]; g = t.bgDeep[1]; b = t.bgDeep[2]; break;
	case 1: r = t.bgBase[0]; g = t.bgBase[1]; b = t.bgBase[2]; break;
	case 2: r = t.bgSurface[0]; g = t.bgSurface[1]; b = t.bgSurface[2]; break;
	case 3: r = t.bgElevated[0]; g = t.bgElevated[1]; b = t.bgElevated[2]; break;
	case 4: r = t.textPri[0]; g = t.textPri[1]; b = t.textPri[2]; break;
	case 5: r = t.accent[0]; g = t.accent[1]; b = t.accent[2]; break;
	case 6: r = t.success[0]; g = t.success[1]; b = t.success[2]; break;
	}
}

void AetherApp::SetThemeSlotColor(Theme::ThemeData& t, int slot, float r, float g, float b) {
	switch (slot) {
	case 0: t.bgDeep[0]=r; t.bgDeep[1]=g; t.bgDeep[2]=b; break;
	case 1: t.bgBase[0]=r; t.bgBase[1]=g; t.bgBase[2]=b; break;
	case 2: t.bgSurface[0]=r; t.bgSurface[1]=g; t.bgSurface[2]=b; break;
	case 3: t.bgElevated[0]=r; t.bgElevated[1]=g; t.bgElevated[2]=b; break;
	case 4: t.textPri[0]=r; t.textPri[1]=g; t.textPri[2]=b;

		t.textSec[0]=r*0.71f; t.textSec[1]=g*0.71f; t.textSec[2]=b*0.71f;
		t.textMut[0]=r*0.48f; t.textMut[1]=g*0.48f; t.textMut[2]=b*0.48f;
		break;
	case 5: t.accent[0]=r; t.accent[1]=g; t.accent[2]=b; break;
	case 6: t.success[0]=r; t.success[1]=g; t.success[2]=b; break;
	}
}

void AetherApp::ResetThemeToDefault(int themeIndex) {
	if (themeIndex >= 0 && themeIndex < uiThemeCount && uiThemeDefaults[themeIndex]) {
		uiThemes[themeIndex] = *uiThemeDefaults[themeIndex];
		themeEdited[themeIndex] = false;
		if (themeIndex == currentTheme) {
			Theme::ApplyTheme(uiThemes[themeIndex]);
			accentPicker.SetRGB(uiThemes[themeIndex].accent[0], uiThemes[themeIndex].accent[1], uiThemes[themeIndex].accent[2]);
			if (hWnd) { extern void ApplyAetherWindowTheme(HWND); ApplyAetherWindowTheme(hWnd); }
		}
	}
}

void AetherApp::ExportThemeToFile(int themeIndex) {
		if (themeIndex < 0 || themeIndex >= uiThemeCount)
			return;
		Theme::ThemeData& t = uiThemes[themeIndex];

		wchar_t exe[MAX_PATH];
		if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0)
			return;
		std::wstring dir(exe);
		size_t slash = dir.rfind(L'\\');
		if (slash == std::wstring::npos)
			return;
		dir = dir.substr(0, slash + 1) + L"themes";
		CreateDirectoryW(dir.c_str(), nullptr);

		// build a safe file name from the theme name
		std::wstring safe = t.name ? t.name : L"theme";
		std::wstring file;
		for (wchar_t c : safe) {
			if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'-' || c == L'_')
				file += c;
			else if (c == L' ')
				file += L'_';
		}
		if (file.empty())
			file = L"theme";

		char hex[16];
		auto rgb = [&](const float* c) { sprintf_s(hex, "#%02X%02X%02X",
			(int)(c[0] * 255.0f + 0.5f) & 255, (int)(c[1] * 255.0f + 0.5f) & 255, (int)(c[2] * 255.0f + 0.5f) & 255); return hex; };
		auto rgba = [&](const float* c) { sprintf_s(hex, "#%02X%02X%02X%02X",
			(int)(c[0] * 255.0f + 0.5f) & 255, (int)(c[1] * 255.0f + 0.5f) & 255, (int)(c[2] * 255.0f + 0.5f) & 255, (int)(c[3] * 255.0f + 0.5f) & 255); return hex; };

		std::string nameUtf8 = WideToUtf8(safe);
		// escape and carry the background URL so a theme can restore its picture
		std::string bgUrlUtf8;
		for (char c : WideToUtf8(bgImageUrl)) {
			if (c == '\\' || c == '"') bgUrlUtf8 += '\\';
			bgUrlUtf8 += c;
		}
		std::ostringstream f;
		f << "{\"name\": \"" << nameUtf8 << "\",\r\n"
			<< "\"bgDeep\": \"" << rgb(t.bgDeep) << "\", \"bgBase\": \"" << rgb(t.bgBase) << "\",\r\n"
			<< "\"bgSurface\": \"" << rgb(t.bgSurface) << "\", \"bgElevated\": \"" << rgb(t.bgElevated) << "\",\r\n"
			<< "\"bgHover\": \"" << rgb(t.bgHover) << "\",\r\n"
			<< "\"textPrimary\": \"" << rgb(t.textPri) << "\", \"textSecondary\": \"" << rgb(t.textSec) << "\",\r\n"
			<< "\"textMuted\": \"" << rgb(t.textMut) << "\",\r\n"
			<< "\"borderSubtle\": \"" << rgba(t.borderSub) << "\", \"borderNormal\": \"" << rgba(t.borderNorm) << "\",\r\n"
			<< "\"accent\": \"" << rgb(t.accent) << "\", \"success\": \"" << rgb(t.success) << "\", \"bgUrl\": \"" << bgUrlUtf8 << "\"}\r\n";

		std::ofstream out(dir + L"\\" + file + L".json", std::ios::binary);
		if (!out.is_open())
			return;
		out << f.str();
		driver.DebugLog("THEME", "theme exported: %S.json", file.c_str());
		// show the user it worked
		ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void AetherApp::DrawThemeSelector(float x, float& y, float w) {
	int cols = 4;
	float cardW = (w - (cols - 1) * 8.0f) / (float)cols;
	float cardH = 64.0f;
	float gap = 8.0f;

	for (int i = 0; i < uiThemeCount; i++) {
		int col = i % cols;
		int row = i / cols;
		float cx = x + col * (cardW + gap);
		float cy = y + row * (cardH + gap);

		Theme::ThemeData& t = uiThemes[i];

		bool hovered = PointInRect(mouseX, mouseY, cx, cy, cardW, cardH);
		themeHoverT[i] = Lerp(themeHoverT[i], hovered ? 1.0f : 0.0f, deltaTime * Theme::Anim::SpeedFast);
		bool isActive = (i == currentTheme);

		D2D1_COLOR_F cardBg = D2D1::ColorF(t.bgSurface[0], t.bgSurface[1], t.bgSurface[2]);
		renderer.FillRoundedRect(cx, cy, cardW, cardH, 8, cardBg);

		D2D1_COLOR_F accentCol = D2D1::ColorF(t.accent[0], t.accent[1], t.accent[2]);
		D2D1_COLOR_F bgCol = D2D1::ColorF(t.bgBase[0], t.bgBase[1], t.bgBase[2]);
		renderer.FillRoundedRect(cx + 4, cy + 4, cardW - 8, 12, 4, bgCol);
		renderer.FillRoundedRect(cx + 4, cy + 4, (cardW - 8) * 0.5f, 12, 4, accentCol);

		D2D1_COLOR_F nameCol = D2D1::ColorF(t.textPri[0], t.textPri[1], t.textPri[2]);
		renderer.DrawText(t.name, cx + 8, cy + 22, cardW - 40, 20, nameCol, renderer.pFontSmall, Renderer::AlignLeft);

		float dotY = cy + 46;
		float dotR = 5.0f;
		float dotGap = 13.0f;
		float dotStartX = cx + 10;

		for (int s = 0; s < THEME_SLOT_COUNT; s++) {
			float dCX = dotStartX + s * dotGap;
			float dCY = dotY;
			float sr, sg, sb;
			GetThemeSlotColor(t, s, sr, sg, sb);

			D2D1_COLOR_F dotCol = D2D1::ColorF(sr, sg, sb);
			renderer.FillCircle(dCX, dCY, dotR, dotCol);
			renderer.DrawCircle(dCX, dCY, dotR, D2D1::ColorF(0.5f, 0.5f, 0.5f, 0.3f), 0.5f);

			bool dotHovered = PointInRect(mouseX, mouseY, dCX - dotR, dCY - dotR, dotR * 2, dotR * 2);
			if (dotHovered) {
				renderer.DrawCircle(dCX, dCY, dotR + 2, Theme::AccentPrimary(), 1.5f);
				Tooltip::Show(mouseX, mouseY, themeSlotNames[s], deltaTime);
			}

			if (dotHovered && mouseClicked) {

				if (!isActive) {
					currentTheme = i;
					Theme::ApplyTheme(t);
					if (!t.bgUrl.empty()) {
						bgImageUrl = t.bgUrl;
						StartBgUrlDownload(bgImageUrl);
					}
					accentPicker.SetRGB(t.accent[0], t.accent[1], t.accent[2]);
					if (hWnd) { extern void ApplyAetherWindowTheme(HWND); ApplyAetherWindowTheme(hWnd); }
				}

				editingTheme = i;
				editingSlot = s;
				slotPicker.SetRGB(sr, sg, sb);
			}
		}

		if (isActive) {
			renderer.DrawRoundedRect(cx, cy, cardW, cardH, 8, Theme::AccentPrimary(), 2.0f);

			float badgeR = 10.0f;
			float badgeCX = cx + cardW - badgeR - 4;
			float badgeCY = cy + badgeR + 4;
			renderer.FillCircle(badgeCX, badgeCY, badgeR, Theme::AccentPrimary());
			renderer.DrawCircle(badgeCX, badgeCY, badgeR, D2D1::ColorF(0xFFFFFF, 0.3f), 1.0f);
			renderer.DrawText(L"\x2713", badgeCX - 7, badgeCY - 7, 14, 14, D2D1::ColorF(0xFFFFFF), renderer.pFontSmall, Renderer::AlignCenter);

			float resetX = cx + cardW - 38;
			float resetY = cy + 24;
			float resetW = 32, resetH = 16;
			float expX = resetX - 56, expW = 50;
			bool expHovered = PointInRect(mouseX, mouseY, expX, resetY, expW, resetH);
			if (expHovered) {
				renderer.FillRoundedRect(expX, resetY, expW, resetH, 3, Theme::BgHover());
				Tooltip::Show(mouseX, mouseY, L"Save this theme as themes/<name>.json (appears after restart)", deltaTime);
			}
			renderer.DrawText(L"Export", expX, resetY, expW, resetH,
				expHovered ? Theme::TextPrimary() : Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignCenter);
			if (expHovered && mouseClicked) {
				ExportThemeToFile(i);
				mouseClicked = false;
			}
			bool resetHovered = PointInRect(mouseX, mouseY, resetX, resetY, resetW, resetH);
			D2D1_COLOR_F resetBg = resetHovered ? Theme::BgHover() : D2D1::ColorF(0, 0, 0, 0);
			if (resetHovered) {
				renderer.FillRoundedRect(resetX, resetY, resetW, resetH, 3, resetBg);
				Tooltip::Show(mouseX, mouseY, L"Reset this theme to default colors", deltaTime);
			}
			renderer.DrawText(L"Reset", resetX, resetY, resetW, resetH,
				resetHovered ? Theme::TextPrimary() : Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignCenter);
			if (resetHovered && mouseClicked) {
				ResetThemeToDefault(i);
				editingTheme = -1;
				editingSlot = -1;
				AutoSaveConfig();
			}
		} else {
			D2D1_COLOR_F border = LerpColor(D2D1::ColorF(t.borderSub[0], t.borderSub[1], t.borderSub[2], t.borderSub[3]),
				accentCol, themeHoverT[i] * 0.5f);
			renderer.DrawRoundedRect(cx, cy, cardW, cardH, 8, border);
		}

		if (hovered && mouseClicked && !isActive) {

			bool clickedDot = false;
			for (int s = 0; s < THEME_SLOT_COUNT; s++) {
				float dCX = dotStartX + s * dotGap;
				if (PointInRect(mouseX, mouseY, dCX - dotR, dotY - dotR, dotR * 2, dotR * 2)) {
					clickedDot = true; break;
				}
			}
			if (!clickedDot) {
				currentTheme = i;
				Theme::ApplyTheme(t);
				if (!t.bgUrl.empty()) {
					bgImageUrl = t.bgUrl;
					StartBgUrlDownload(bgImageUrl);
				}
				accentPicker.SetRGB(t.accent[0], t.accent[1], t.accent[2]);
				wchar_t hexBuf[16];
				swprintf_s(hexBuf, L"#%02X%02X%02X", (int)(t.accent[0] * 255), (int)(t.accent[1] * 255), (int)(t.accent[2] * 255));
				wcscpy_s(hexColorInput.buffer, hexBuf);
				hexColorInput.cursor = (int)wcslen(hexBuf);
				if (hWnd) { extern void ApplyAetherWindowTheme(HWND); ApplyAetherWindowTheme(hWnd); }
				editingTheme = -1;
				editingSlot = -1;
				AutoSaveConfig();
			}
		}
	}

	int rows = (uiThemeCount + cols - 1) / cols;
	y += rows * (cardH + gap) + 8.0f;

	// reload button: re-read themes/*.json so updated files replace existing themes
	{
		themeReloadBtn.x = x;
		themeReloadBtn.y = y;
		themeReloadBtn.width = 130;
		themeReloadBtn.height = 26;
		if (themeReloadBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
			int fileThemeCount2 = Theme::LoadThemesFromExeFolder();
			// removal pass: drop themes whose file is gone, restore overwritten built-ins
			static const Theme::ThemeData* builtinDefaults[12] = {
				&Theme::Themes::Midnight, &Theme::Themes::Abyss, &Theme::Themes::Nord, &Theme::Themes::Void,
				&Theme::Themes::Rose, &Theme::Themes::Ember, &Theme::Themes::Matcha, &Theme::Themes::Lavender,
				&Theme::Themes::Snow, &Theme::Themes::Linen, &Theme::Themes::Frost, &Theme::Themes::Blossom
			};
			for (int j = uiThemeCount - 1; j >= 0; j--) {
				bool stillInFiles = false;
				for (int i = 0; i < fileThemeCount2; i++) {
					if (_wcsicmp(uiThemes[j].name, Theme::FileThemes[i].name) == 0) { stillInFiles = true; break; }
				}
				if (stillInFiles)
					continue;
				// the visible background came from this theme - drop it with the theme
				if (!uiThemes[j].bgUrl.empty() && _wcsicmp(uiThemes[j].bgUrl.c_str(), bgImageUrl.c_str()) == 0) {
					if (bgImageBitmap) { bgImageBitmap->Release(); bgImageBitmap = nullptr; }
					for (ID2D1Bitmap* b : bgGifBitmaps) if (b) b->Release();
					bgGifBitmaps.clear(); bgGifDelays.clear(); bgGifFramesBuf.clear();
					bgIsGif = false; bgGifFrame = 0; bgGifElapsed = 0.0;
					bgLastPixels.clear(); bgLastPixels.shrink_to_fit(); bgLastW = bgLastH = 0;
					bgImagePath.clear(); bgImageUrl.clear(); bgImageLoaded = false;
					DeleteFileW(GetBgCachePath().c_str());
				}
				if (j < 12) {
					// file theme had overwritten this built-in slot - restore it
					if (uiThemeDefaults[j] != builtinDefaults[j]) {
						uiThemes[j] = *builtinDefaults[j];
						uiThemeDefaults[j] = builtinDefaults[j];
						themeEdited[j] = false;
					}
				} else {
					// appended file theme - delete the slot
					for (int k = j; k < uiThemeCount - 1; k++) {
						uiThemes[k] = uiThemes[k + 1];
						uiThemeDefaults[k] = uiThemeDefaults[k + 1];
						themeEdited[k] = themeEdited[k + 1];
					}
					uiThemeCount--;
					if (currentTheme == j) currentTheme = 0;
					else if (currentTheme > j) currentTheme--;
					if (editingTheme == j) { editingTheme = -1; editingSlot = -1; }
					else if (editingTheme > j) editingTheme--;
				}
			}
			for (int i = 0; i < fileThemeCount2; i++) {
				int existing = -1;
				for (int j = 0; j < uiThemeCount; j++) {
					if (_wcsicmp(uiThemes[j].name, Theme::FileThemes[i].name) == 0) { existing = j; break; }
				}
				if (existing >= 0) {
					uiThemes[existing] = Theme::FileThemes[i];
					Theme::StableThemeDefaults.push_back(Theme::FileThemes[i]);
					uiThemeDefaults[existing] = &Theme::StableThemeDefaults.back();
					themeEdited[existing] = false;
				} else if (uiThemeCount < MAX_THEMES) {
					uiThemes[uiThemeCount] = Theme::FileThemes[i];
					Theme::StableThemeDefaults.push_back(Theme::FileThemes[i]);
					uiThemeDefaults[uiThemeCount] = &Theme::StableThemeDefaults.back();
					themeEdited[uiThemeCount] = false;
					uiThemeCount++;
				}
			}
			if (currentTheme >= 0 && currentTheme < uiThemeCount) {
				Theme::ApplyTheme(uiThemes[currentTheme]);
				accentPicker.SetRGB(uiThemes[currentTheme].accent[0], uiThemes[currentTheme].accent[1], uiThemes[currentTheme].accent[2]);
				if (hWnd) { extern void ApplyAetherWindowTheme(HWND); ApplyAetherWindowTheme(hWnd); }
			}
			mouseClicked = false;
		}
		themeReloadBtn.Draw(renderer);
		y += 34.0f;
	}

	if (editingTheme >= 0 && editingTheme < uiThemeCount && editingSlot >= 0) {
		Theme::ThemeData& et = uiThemes[editingTheme];

		float pickerPanelW = w;
		float pickerPanelH = slotPicker.GetTotalHeight() + 72;
		renderer.FillRoundedRect(x, y, pickerPanelW, pickerPanelH, 8, Theme::BgElevated());
		renderer.DrawRoundedRect(x, y, pickerPanelW, pickerPanelH, 8, Theme::BorderAccent());

		wchar_t editLabel[128];
		swprintf_s(editLabel, L"Editing: %s \x2022 %s", et.name, themeSlotNames[editingSlot]);
		renderer.DrawText(editLabel, x + 12, y + 6, pickerPanelW - 80, 20, Theme::TextAccent(), renderer.pFontSmall);

		{
			float closeX = x + pickerPanelW - 60, closeY = y + 6, closeW = 48, closeH = 20;
			bool closeHovered = PointInRect(mouseX, mouseY, closeX, closeY, closeW, closeH);
			if (closeHovered) renderer.FillRoundedRect(closeX, closeY, closeW, closeH, 4, Theme::BgHover());
			renderer.DrawText(L"Close", closeX, closeY, closeW, closeH,
				closeHovered ? Theme::TextPrimary() : Theme::TextMuted(), renderer.pFontSmall, Renderer::AlignCenter);
			if (closeHovered && mouseClicked) {
				editingTheme = -1; editingSlot = -1;
			}
		}

		slotPicker.x = x + 12;
		slotPicker.y = y + 30;
		slotPicker.width = pickerPanelW * 0.45f;
		if (slotPicker.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime)) {
			float r, g, b;
			slotPicker.GetRGB(r, g, b);
			SetThemeSlotColor(et, editingSlot, r, g, b);
			if (editingTheme >= 0 && editingTheme < uiThemeCount)
				themeEdited[editingTheme] = true;

			if (editingTheme == currentTheme) {
				Theme::ApplyTheme(et);
				if (editingSlot == 5) {
					accentPicker.SetRGB(r, g, b);
					wchar_t hexBuf[16];
					swprintf_s(hexBuf, L"#%02X%02X%02X", (int)(r * 255), (int)(g * 255), (int)(b * 255));
					wcscpy_s(hexColorInput.buffer, hexBuf);
					hexColorInput.cursor = (int)wcslen(hexBuf);
				}
				if (hWnd) { extern void ApplyAetherWindowTheme(HWND); ApplyAetherWindowTheme(hWnd); }
			}
			AutoSaveConfig();
		}
		slotPicker.Draw(renderer);

		{
			float hexLabelY = slotPicker.y + slotPicker.GetTotalHeight() + 4;
			renderer.DrawText(L"Hex:", x + 12, hexLabelY, 30, 24, Theme::TextMuted(), renderer.pFontSmall);
			slotHexInput.x = x + 44;
			slotHexInput.y = hexLabelY;
			slotHexInput.width = slotPicker.width - 34;
			slotHexInput.Update(mouseX, mouseY, mouseDown, mouseClicked, deltaTime);
			slotHexInput.Draw(renderer);

			if (!slotHexInput.focused) {
				float pr, pg, pb;
				slotPicker.GetRGB(pr, pg, pb);
				wchar_t hb[16];
				swprintf_s(hb, L"#%02X%02X%02X", (int)(pr*255), (int)(pg*255), (int)(pb*255));
				wcscpy_s(slotHexInput.buffer, hb);
				slotHexInput.cursor = (int)wcslen(hb);
			}
		}

		float slotBtnX = x + pickerPanelW * 0.5f + 20;
		float slotBtnY = y + 32;
		for (int s = 0; s < THEME_SLOT_COUNT; s++) {
			float sr, sg, sb;
			GetThemeSlotColor(et, s, sr, sg, sb);
			float bx = slotBtnX, by = slotBtnY + s * 26.0f;
			float bw = pickerPanelW * 0.45f - 20, bh = 22.0f;

			bool slotActive = (s == editingSlot);
			bool slotHov = PointInRect(mouseX, mouseY, bx, by, bw, bh);

			D2D1_COLOR_F slotBg = slotActive ? Theme::AccentDim() : (slotHov ? Theme::BgHover() : D2D1::ColorF(0, 0, 0, 0));
			renderer.FillRoundedRect(bx, by, bw, bh, 4, slotBg);

			renderer.FillCircle(bx + 10, by + bh * 0.5f, 5, D2D1::ColorF(sr, sg, sb));
			renderer.DrawCircle(bx + 10, by + bh * 0.5f, 5, Theme::BorderSubtle(), 0.5f);

			D2D1_COLOR_F lblCol = slotActive ? Theme::AccentPrimary() : (slotHov ? Theme::TextPrimary() : Theme::TextSecondary());
			renderer.DrawText(themeSlotNames[s], bx + 22, by, bw - 22, bh, lblCol, renderer.pFontSmall);

			if (slotHov && mouseClicked) {
				editingSlot = s;
				slotPicker.SetRGB(sr, sg, sb);
			}
		}

		y += pickerPanelH + 8.0f;
	}
}

void AetherApp::DrawConfigManager(float x, float& y, float w) {
	RefreshConfigFiles();

	SectionHeader sec;
	sec.Layout(x, y, w, L"CONFIGS");
	y += sec.Draw(renderer);

	float buttonW = 96.0f;
	float gap = 8.0f;
	float buttonY = y;
	float saveX = x + w - buttonW * 2.0f - gap;
	float loadX = x + w - buttonW;

	saveConfigBtn.Layout(saveX, buttonY, buttonW, 28, L"Save As", false);
	if (saveConfigBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		SaveConfigWithDialog();
	}
	saveConfigBtn.Draw(renderer);

	loadConfigBtn.Layout(loadX, buttonY, buttonW, 28, L"Load File", false);
	if (loadConfigBtn.Update(mouseX, mouseY, mouseClicked, deltaTime)) {
		LoadConfigWithDialog();
	}
	loadConfigBtn.Draw(renderer);

	std::wstring activeName = L"Last session";
	if (!activeConfigPath.empty()) {
		size_t slash = activeConfigPath.find_last_of(L"\\/");
		activeName = (slash == std::wstring::npos) ? activeConfigPath : activeConfigPath.substr(slash + 1);
	}
	renderer.DrawText(activeName.c_str(), x + 4, y, saveX - x - 12, 28, Theme::TextSecondary(), renderer.pFontSmall);
	y += 36;

	{
		const wchar_t* hint =
			capturingHotkeySlot >= 0
			? L"Press a key combination to bind  (Esc to cancel)"
			: L"Click a slot's badge to set hotkey";
		renderer.DrawText(hint, x + 4, y, w - 8, 22,
			capturingHotkeySlot >= 0 ? Theme::TextPrimary() : Theme::TextMuted(),
			renderer.pFontSmall);
		y += 26;
	}

	if (configEntries.empty()) {
		renderer.FillRoundedRect(x, y, w, 30, 6, Theme::BgElevated());
		renderer.DrawRoundedRect(x, y, w, 30, 6, Theme::BorderSubtle());
		renderer.DrawText(L"No configs in config folder", x + 10, y, w - 20, 30, Theme::TextMuted(), renderer.pFontSmall);
		y += 38;
		return;
	}

	float rowH = 30.0f;
	for (int i = 0; i < (int)configEntries.size(); i++) {
		float rowY = y + i * (rowH + 6.0f);
		bool selected = (i == selectedConfigIndex);
		bool hovered = PointInRect(mouseX, mouseY, x, rowY, w, rowH);
		D2D1_COLOR_F bg = selected ? Theme::AccentDim() : (hovered ? Theme::BgHover() : Theme::BgElevated());
		renderer.FillRoundedRect(x, rowY, w, rowH, 6, bg);
		renderer.DrawRoundedRect(x, rowY, w, rowH, 6, selected ? Theme::BorderAccent() : Theme::BorderSubtle());

		float miniW = 54.0f;
		float autosaveBtnW = 36.0f;
		float deleteBtnX = x + w - miniW - 8.0f;
		float loadBtnX   = deleteBtnX - miniW - 6.0f;
		float saveBtnX   = loadBtnX   - miniW - 6.0f;
		float autosaveBtnX = saveBtnX - autosaveBtnW - 6.0f;
		float btnY = rowY + 4.0f;
		float btnH = rowH - 8.0f;
		bool saveHovered   = PointInRect(mouseX, mouseY, saveBtnX,   btnY, miniW, btnH);
		bool loadHovered   = PointInRect(mouseX, mouseY, loadBtnX,   btnY, miniW, btnH);
		bool deleteHovered = PointInRect(mouseX, mouseY, deleteBtnX, btnY, miniW, btnH);
		bool autosaveHovered = PointInRect(mouseX, mouseY, autosaveBtnX, btnY, autosaveBtnW, btnH);

		float hotkeyW = 110.0f;
		float hotkeyX = autosaveBtnX - hotkeyW - 8.0f;
		float hotkeyY = btnY;
		float hotkeyH = btnH;
		bool hotkeyHovered = (i < kConfigHotkeyCount) && PointInRect(mouseX, mouseY, hotkeyX, hotkeyY, hotkeyW, hotkeyH);

		renderer.DrawText(configEntries[i].name.c_str(), x + 10, rowY,
			(i < kConfigHotkeyCount ? hotkeyX : autosaveBtnX) - x - 18, rowH,
			selected ? Theme::TextPrimary() : Theme::TextSecondary(), renderer.pFontSmall);

		if (i < kConfigHotkeyCount) {
			bool capturing = (capturingHotkeySlot == i);
			std::wstring label;
			if (capturing)             label = L"press keys...";
			else if (configHotkeys[i].vk == 0) label = L"unbinded";
			else                       label = HotkeyLabelForSlot(i + 1);

			D2D1_COLOR_F bg = capturing
				? Theme::AccentPrimary()
				: (hotkeyHovered ? Theme::AccentPrimary() : Theme::AccentDim());
			renderer.FillRoundedRect(hotkeyX, hotkeyY, hotkeyW, hotkeyH, 5, bg);
			renderer.DrawRoundedRect(hotkeyX, hotkeyY, hotkeyW, hotkeyH, 5,
				(capturing || hotkeyHovered) ? Theme::BorderAccent() : Theme::BorderSubtle());
			renderer.DrawText(label.c_str(), hotkeyX, hotkeyY, hotkeyW, hotkeyH,
				(capturing || hotkeyHovered) ? D2D1::ColorF(0xFFFFFF) : Theme::TextPrimary(),
				renderer.pFontSmall, Renderer::AlignCenter);
		}

		D2D1_COLOR_F saveBg = saveHovered ? Theme::AccentPrimary() : Theme::AccentDim();
		renderer.FillRoundedRect(saveBtnX, btnY, miniW, btnH, 5, saveBg);
		renderer.DrawRoundedRect(saveBtnX, btnY, miniW, btnH, 5,
			saveHovered ? Theme::BorderAccent() : Theme::BorderSubtle());
		renderer.DrawText(L"Save", saveBtnX, btnY, miniW, btnH,
			saveHovered ? D2D1::ColorF(0xFFFFFF) : Theme::TextPrimary(),
			renderer.pFontSmall, Renderer::AlignCenter);

		D2D1_COLOR_F loadBg = loadHovered ? Theme::AccentPrimary() : Theme::AccentDim();
		renderer.FillRoundedRect(loadBtnX, btnY, miniW, btnH, 5, loadBg);
		renderer.DrawRoundedRect(loadBtnX, btnY, miniW, btnH, 5,
			loadHovered ? Theme::BorderAccent() : Theme::BorderSubtle());
		renderer.DrawText(L"Load", loadBtnX, btnY, miniW, btnH,
			loadHovered ? D2D1::ColorF(0xFFFFFF) : Theme::TextPrimary(),
			renderer.pFontSmall, Renderer::AlignCenter);

		D2D1_COLOR_F deleteIdle = Theme::Error();
		deleteIdle.a = 0.18f;
		D2D1_COLOR_F deleteBg = deleteHovered ? Theme::Error() : deleteIdle;
		renderer.FillRoundedRect(deleteBtnX, btnY, miniW, btnH, 5, deleteBg);
		renderer.DrawRoundedRect(deleteBtnX, btnY, miniW, btnH, 5,
			deleteHovered ? Theme::Error() : Theme::BorderSubtle());
		renderer.DrawText(L"Delete", deleteBtnX, btnY, miniW, btnH,
			deleteHovered ? D2D1::ColorF(0xFFFFFF) : Theme::TextPrimary(),
			renderer.pFontSmall, Renderer::AlignCenter);

		{
			bool asOn = configEntries[i].autoSave;
			D2D1_COLOR_F asBg = asOn ? Theme::AccentPrimary() : Theme::BgElevated();
			asBg.a = asOn ? 1.0f : 0.6f;
			renderer.FillRoundedRect(autosaveBtnX, btnY, autosaveBtnW, btnH, 5, asBg);
			renderer.DrawRoundedRect(autosaveBtnX, btnY, autosaveBtnW, btnH, 5,
				asOn ? Theme::BorderAccent() : Theme::BorderSubtle());
			renderer.DrawText(L"A", autosaveBtnX, btnY, autosaveBtnW, btnH,
				asOn ? D2D1::ColorF(0xFFFFFF) : Theme::TextMuted(),
				renderer.pFontSmall, Renderer::AlignCenter);
			if (autosaveHovered) Tooltip::ShowFor(autosaveBtnX, btnY, autosaveBtnW, btnH, mouseX, mouseY,
				asOn ? L"Auto-save ON: changes save to this config." : L"Auto-save OFF: changes only go to _autosave.cfg",
				deltaTime);
		}

		if (mouseClicked) {
			if (hotkeyHovered && i < kConfigHotkeyCount) {

				capturingHotkeySlot = (capturingHotkeySlot == i) ? -1 : i;
				break;
			}
			if (autosaveHovered) {
				configEntries[i].autoSave = !configEntries[i].autoSave;
				SaveAutosaveFlags();
				break;
			}
			if (saveHovered) {
				selectedConfigIndex = i;
				activeConfigPath = configEntries[i].path;
				SaveConfig(activeConfigPath);
				SaveLastLoadedMarker();
				RefreshConfigFiles();
				break;
			}
			else if (loadHovered) {
				selectedConfigIndex = i;
				activeConfigPath = configEntries[i].path;
				loadingFromFile = true;
				LoadConfig(activeConfigPath);
				loadingFromFile = false;

				suppressNamedAutosave = true;
				ApplyAllSettings();
				SaveLastLoadedMarker();
				RefreshConfigFiles();
				break;
			}
			else if (deleteHovered) {

				std::wstring prompt = L"Delete config '" + configEntries[i].name + L"'?\nThis cannot be undone.";
				PrepareModalDialog();
				int res = MessageBoxW(hWnd, prompt.c_str(), L"Delete config",
					MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
				if (res == IDYES) {
					std::wstring victim = configEntries[i].path;
					DeleteFileW(victim.c_str());
					if (_wcsicmp(victim.c_str(), activeConfigPath.c_str()) == 0) {
						activeConfigPath.clear();
						SaveLastLoadedMarker();
					}
					selectedConfigIndex = -1;
					RefreshConfigFiles();
				}
				break;
			}
			else if (hovered) {
				selectedConfigIndex = i;
			}
		}
	}

	y += (float)configEntries.size() * (rowH + 6.0f) + 4.0f;

	sec.Layout(x, y, w, L"PER-APP PROFILES");
	y += sec.Draw(renderer);

	{
		float toggleW = 130.0f;
		float toggleH = 22.0f;
		float toggleX = x;
		float toggleY = y;
		bool toggleHover = PointInRect(mouseX, mouseY, toggleX, toggleY, toggleW, toggleH);
		std::wstring label = appProfilesEnabled ? L"Auto-switch: ON" : L"Auto-switch: OFF";
		D2D1_COLOR_F bg = appProfilesEnabled
			? (toggleHover ? Theme::AccentPrimary() : Theme::AccentDim())
			: (toggleHover ? Theme::BgHover() : Theme::BgElevated());
		renderer.FillRoundedRect(toggleX, toggleY, toggleW, toggleH, 5, bg);
		renderer.DrawRoundedRect(toggleX, toggleY, toggleW, toggleH, 5,
			(appProfilesEnabled || toggleHover) ? Theme::BorderAccent() : Theme::BorderSubtle());
		renderer.DrawText(label.c_str(), toggleX, toggleY, toggleW, toggleH,
			(appProfilesEnabled || toggleHover) ? D2D1::ColorF(0xFFFFFF) : Theme::TextPrimary(),
			renderer.pFontSmall, Renderer::AlignCenter);
		if (toggleHover && mouseClicked) {
			appProfilesEnabled = !appProfilesEnabled;
			lastForegroundProcess.clear();
			SaveAppProfiles();
		}

		float addW = 240.0f;
		float addX = x + w - addW;
		bool addHover = PointInRect(mouseX, mouseY, addX, toggleY, addW, toggleH);
		D2D1_COLOR_F addBg = addHover ? Theme::AccentPrimary() : Theme::AccentDim();
		renderer.FillRoundedRect(addX, toggleY, addW, toggleH, 5, addBg);
		renderer.DrawRoundedRect(addX, toggleY, addW, toggleH, 5,
			addHover ? Theme::BorderAccent() : Theme::BorderSubtle());
		std::wstring addLabel;
		if (lastForeignForeground.empty())
			addLabel = L"+ Add  (focus another window first)";
		else
			addLabel = L"+ Add  " + lastForeignForeground;
		renderer.DrawText(addLabel.c_str(), addX, toggleY, addW, toggleH,
			addHover ? D2D1::ColorF(0xFFFFFF) : Theme::TextPrimary(),
			renderer.pFontSmall, Renderer::AlignCenter);
		if (addHover && mouseClicked) AddAppProfileFromForeground();

		y += toggleH + 8.0f;
	}

	renderer.DrawText(
		L"When the foreground window matches a process here, its profile loads automatically.",
		x + 2, y, w - 4, 18, Theme::TextMuted(), renderer.pFontSmall);
	y += 22.0f;

	if (appProfiles.empty()) {
		renderer.FillRoundedRect(x, y, w, 28, 6, Theme::BgElevated());
		renderer.DrawRoundedRect(x, y, w, 28, 6, Theme::BorderSubtle());
		renderer.DrawText(L"No app profiles yet. Click '+ Add current foreground' to map one.",
			x + 10, y, w - 20, 28, Theme::TextMuted(), renderer.pFontSmall);
		y += 34.0f;
		return;
	}

	float appRowH = 28.0f;
	int removeIdx = -1;
	for (int i = 0; i < (int)appProfiles.size(); ++i) {
		float rowY = y + i * (appRowH + 4.0f);
		renderer.FillRoundedRect(x, rowY, w, appRowH, 6, Theme::BgElevated());
		renderer.DrawRoundedRect(x, rowY, w, appRowH, 6, Theme::BorderSubtle());

		float removeW = 70.0f;
		float removeX = x + w - removeW - 8.0f;
		float btnY = rowY + 3.0f;
		float btnH = appRowH - 6.0f;
		bool removeHover = PointInRect(mouseX, mouseY, removeX, btnY, removeW, btnH);

		std::wstring cfgName = appProfiles[i].configPath;
		size_t slash = cfgName.find_last_of(L"\\/");
		if (slash != std::wstring::npos) cfgName = cfgName.substr(slash + 1);
		std::wstring line = appProfiles[i].processName + L"  ->  " + cfgName;
		renderer.DrawText(line.c_str(), x + 10, rowY, removeX - x - 18, appRowH,
			Theme::TextPrimary(), renderer.pFontSmall);

		D2D1_COLOR_F rmBg = removeHover
			? Theme::Error()
			: D2D1::ColorF(Theme::Error().r, Theme::Error().g, Theme::Error().b, 0.18f);
		renderer.FillRoundedRect(removeX, btnY, removeW, btnH, 5, rmBg);
		renderer.DrawRoundedRect(removeX, btnY, removeW, btnH, 5,
			removeHover ? Theme::BorderAccent() : Theme::BorderSubtle());
		renderer.DrawText(L"Remove", removeX, btnY, removeW, btnH,
			removeHover ? D2D1::ColorF(0xFFFFFF) : Theme::TextPrimary(),
			renderer.pFontSmall, Renderer::AlignCenter);

		if (mouseClicked && removeHover) {
			removeIdx = i;
		}
	}
	if (removeIdx >= 0) {
		appProfiles.erase(appProfiles.begin() + removeIdx);
		SaveAppProfiles();
	}
	y += (float)appProfiles.size() * (appRowH + 4.0f) + 6.0f;
}

void AetherApp::UpdateHzMeter() {
	if (!driver.penActive.load()) {
		measuredHz = 0;
		return;
	}
	float serviceHz = driver.penHz.load();
	if (serviceHz > 0.1f) {

		measuredHz = Lerp(measuredHz, serviceHz, deltaTime * 3.0f);
	}
}
