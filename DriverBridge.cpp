#include "DriverBridge.h"
#include "StatusSharedReader.h"
#include <ctime>
#include <cstring>

DriverBridge::DriverBridge() {}

DriverBridge::~DriverBridge() {
	try { Stop(); } catch (...) {}
	try { CloseDebugLog(); } catch (...) {}
	if (shmem) { delete shmem; shmem = nullptr; }
}

static std::wstring BridgeDirNextToExe() {
	wchar_t exePath[MAX_PATH] = {};
	DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
	if (n == 0 || n >= MAX_PATH) return L"";
	std::wstring dir(exePath);
	size_t slash = dir.find_last_of(L'\\');
	if (slash == std::wstring::npos) return L"";
	return dir.substr(0, slash + 1);
}

static std::wstring BridgeFallbackTempDir() {
	wchar_t tmp[MAX_PATH] = {};
	DWORD n = GetTempPathW(MAX_PATH, tmp);
	if (n == 0 || n >= MAX_PATH) return L"";
	return std::wstring(tmp);
}

void DriverBridge::OpenDebugLog() {
	std::lock_guard<std::mutex> lock(debugLogMutex);
	OpenDebugLogLocked();
}

void DriverBridge::OpenDebugLogLocked() {
	if (debugLogOpened) return;

	std::wstring dir = BridgeDirNextToExe();
	std::wstring file = dir + L"AetherGUI.log";

	FILE* fp = nullptr;

	errno_t err = _wfopen_s(&fp, file.c_str(), L"ab");
	if (err != 0 || fp == nullptr) {

		std::wstring tmpDir = BridgeFallbackTempDir();
		if (!tmpDir.empty()) {
			file = tmpDir + L"AetherGUI.log";
			err = _wfopen_s(&fp, file.c_str(), L"ab");
		}
	}

	if (fp != nullptr) {
		debugLogFile = fp;
		debugLogOpened = true;
		debugLogPath = file;

		long pos = ftell(fp);
		if (pos == 0) {
			const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
			fwrite(bom, 1, 3, fp);
		}

		time_t t = time(nullptr);
		tm lt;
		localtime_s(&lt, &t);
		char stamp[64];
		strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &lt);
		fprintf(debugLogFile,
			"\n========================================\n"
			"AetherGUI session start %s\n"
			"========================================\n",
			stamp);
		fflush(debugLogFile);
	}
}

void DriverBridge::CloseDebugLog() {
	std::lock_guard<std::mutex> lock(debugLogMutex);
	if (debugLogFile != nullptr) {
		try { fclose(debugLogFile); } catch (...) {}
		debugLogFile = nullptr;
	}
	debugLogOpened = false;
}

static void BridgeFormatTimestamp(char* buf, size_t bufSize) {
	time_t t = time(nullptr);
	tm lt;
	localtime_s(&lt, &t);
	strftime(buf, bufSize, "%Y-%m-%d %H:%M:%S", &lt);
}

void DriverBridge::DebugLog(const char* tag, const char* fmt, ...) {
	char message[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(message, sizeof(message), fmt, ap);
	va_end(ap);
	message[sizeof(message) - 1] = '\0';

	size_t len = strlen(message);
	while (len > 0 && (message[len - 1] == '\n' || message[len - 1] == '\r')) {
		message[--len] = '\0';
	}

	try {
		std::lock_guard<std::mutex> lock(debugLogMutex);
		if (!debugLogOpened) OpenDebugLogLocked();
		if (debugLogFile == nullptr) return;

		char stamp[32];
		BridgeFormatTimestamp(stamp, sizeof(stamp));
		fprintf(debugLogFile, "[%s] [%s] %s\n", stamp, tag ? tag : "", message);
		fflush(debugLogFile);
	}
	catch (...) {}
}

void DriverBridge::DebugLogRaw(const char* tag, const std::string& line) {
	try {
		std::lock_guard<std::mutex> lock(debugLogMutex);
		if (!debugLogOpened) OpenDebugLogLocked();
		if (debugLogFile == nullptr) return;

		char stamp[32];
		BridgeFormatTimestamp(stamp, sizeof(stamp));
		fprintf(debugLogFile, "[%s] [%s] %s\n", stamp, tag ? tag : "SVC", line.c_str());
		fflush(debugLogFile);
	}
	catch (...) {}
}

static std::string FormatLastErrorA(DWORD err) {
	char* msg = nullptr;
	DWORD n = FormatMessageA(
		FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
		nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), (LPSTR)&msg, 0, nullptr);
	std::string out;
	if (n > 0 && msg != nullptr) {
		out.assign(msg, n);
		while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' '))
			out.pop_back();
	}
	if (msg) LocalFree(msg);
	return out;
}

static std::string WideToUtf8(const std::wstring& w) {
	if (w.empty()) return std::string();
	int cb = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
	if (cb <= 1) return std::string();
	std::string out(cb - 1, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), cb, nullptr, nullptr);
	return out;
}

bool DriverBridge::Start(const std::wstring& exePath, const std::string& configFile) {
	OpenDebugLog();

	if (isRunning) {
		DebugLog("BRIDGE", "Start() called but already running");
		return true;
	}

	// Reap a previous session that ended on its own (service crash / pipe close).
	{
		HANDLE oldThread = nullptr;
		{
			std::lock_guard<std::mutex> lock(handleMutex);
			oldThread = hReadThread;
		}
		if (oldThread) WaitForSingleObject(oldThread, 2000);
		std::lock_guard<std::mutex> lock(handleMutex);
		if (isRunning) return true;
		if (hReadThread) {
			if (WaitForSingleObject(hReadThread, 0) == WAIT_OBJECT_0) {
				CloseHandle(hReadThread);
				hReadThread = nullptr;
			} else {
				return false; // previous reader still shutting down
			}
		}
		if (hProcess) { CloseHandle(hProcess); hProcess = nullptr; }
		if (hStdinWrite) { CloseHandle(hStdinWrite); hStdinWrite = nullptr; }
		if (hStdoutRead) { CloseHandle(hStdoutRead); hStdoutRead = nullptr; }
	}

	std::string exePathUtf8 = WideToUtf8(exePath);
	DebugLog("BRIDGE", "Starting service: exe='%s' config='%s'",
		exePathUtf8.c_str(), configFile.c_str());

	DWORD attrs = GetFileAttributesW(exePath.c_str());
	if (attrs == INVALID_FILE_ATTRIBUTES) {
		DWORD err = GetLastError();
		DebugLog("BRIDGE", "Service exe NOT FOUND at '%s' (error 0x%08X: %s)",
			exePathUtf8.c_str(), err, FormatLastErrorA(err).c_str());
		return false;
	}
	if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
		DebugLog("BRIDGE", "Service exe path is a directory: '%s'", exePathUtf8.c_str());
		return false;
	}

	SECURITY_ATTRIBUTES sa;
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;
	sa.lpSecurityDescriptor = nullptr;

	HANDLE hStdinRead, hStdoutWrite;

	if (!CreatePipe(&hStdinRead, &hStdinWrite, &sa, 0)) {
		DWORD err = GetLastError();
		DebugLog("BRIDGE", "CreatePipe(stdin) failed: 0x%08X %s", err, FormatLastErrorA(err).c_str());
		return false;
	}
	if (!CreatePipe(&hStdoutRead, &hStdoutWrite, &sa, 0)) {
		DWORD err = GetLastError();
		DebugLog("BRIDGE", "CreatePipe(stdout) failed: 0x%08X %s", err, FormatLastErrorA(err).c_str());
		CloseHandle(hStdinRead);
		CloseHandle(hStdinWrite);
		return false;
	}

	SetHandleInformation(hStdinWrite, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(hStdoutRead, HANDLE_FLAG_INHERIT, 0);

	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	si.hStdInput = hStdinRead;
	si.hStdOutput = hStdoutWrite;
	si.hStdError = hStdoutWrite;
	si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;

	PROCESS_INFORMATION pi = {};

	std::wstring cmdLine;
	cmdLine.reserve(exePath.size() + configFile.size() + 8);
	cmdLine.push_back(L'"');
	cmdLine += exePath;
	cmdLine.push_back(L'"');
	if (!configFile.empty()) {
		cmdLine.push_back(L' ');
		int cb = MultiByteToWideChar(CP_UTF8, 0, configFile.c_str(), -1, nullptr, 0);
		if (cb > 1) {
			std::wstring wcfg(cb - 1, L'\0');
			MultiByteToWideChar(CP_UTF8, 0, configFile.c_str(), -1, wcfg.data(), cb);
			cmdLine += wcfg;
		}
	}

	std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
	cmdBuf.push_back(L'\0');

	if (!CreateProcessW(
		exePath.c_str(), cmdBuf.data(),
		nullptr, nullptr, TRUE,
		CREATE_NO_WINDOW | HIGH_PRIORITY_CLASS,
		nullptr, nullptr, &si, &pi)) {
		DWORD err = GetLastError();
		DebugLog("BRIDGE", "CreateProcess FAILED for '%s' (error 0x%08X: %s)",
			exePathUtf8.c_str(), err, FormatLastErrorA(err).c_str());
		switch (err) {
		case ERROR_FILE_NOT_FOUND:
			DebugLog("BRIDGE", "  -> Hint: AetherService.exe is missing. Reinstall or rebuild.");
			break;
		case ERROR_ACCESS_DENIED:
			DebugLog("BRIDGE", "  -> Hint: Antivirus / SmartScreen quarantine? Try unblocking the exe.");
			break;
		case ERROR_BAD_EXE_FORMAT:
			DebugLog("BRIDGE", "  -> Hint: 32/64-bit mismatch or corrupted exe.");
			break;
		case ERROR_INVALID_NAME:
			DebugLog("BRIDGE", "  -> Hint: Path contains characters that became invalid after ANSI conversion.");
			break;
		}
		CloseHandle(hStdinRead);
		CloseHandle(hStdinWrite);
		CloseHandle(hStdoutRead);
		CloseHandle(hStdoutWrite);
		hStdinWrite = nullptr;
		hStdoutRead = nullptr;
		return false;
	}

	DebugLog("BRIDGE", "Service started, PID=%lu", (unsigned long)pi.dwProcessId);

	{
		std::lock_guard<std::mutex> lock(handleMutex);
		hProcess = pi.hProcess;
	}
	CloseHandle(pi.hThread);
	CloseHandle(hStdinRead);
	CloseHandle(hStdoutWrite);

	{
		struct { ULONG Version; ULONG ControlMask; ULONG StateMask; } throttling = {};
		throttling.Version = 1;
		throttling.ControlMask = 0x1;
		throttling.StateMask = 0;
		SetProcessInformation(hProcess, ProcessPowerThrottling, &throttling, sizeof(throttling));
	}

	isRunning = true;
	isConnected = true;
	tabletConnected.store(false);
	wacomDriverMode.store(false);
	{
		std::lock_guard<std::mutex> lock(tabletInfoMutex);
		tabletInfo = TabletInfo();
	}

	{
		std::lock_guard<std::mutex> lock(handleMutex);
		hReadThread = CreateThread(nullptr, 0, ReadThreadProc, this, 0, nullptr);
	}
	return true;
}

void DriverBridge::Stop() {
	HANDLE proc = nullptr, in = nullptr, out = nullptr, thread = nullptr;
	bool wasRunning = false;
	{
		std::lock_guard<std::mutex> lock(handleMutex);
		wasRunning = isRunning.exchange(false);
		proc = hProcess;
		in = hStdinWrite;
		out = hStdoutRead;
		thread = hReadThread;
		if (wasRunning && in) {
			const char exitLine[] = "Exit\n";
			DWORD written = 0;
			WriteFile(in, exitLine, (DWORD)(sizeof(exitLine) - 1), &written, nullptr);
		}
		if (out) CancelIoEx(out, nullptr);
		if (thread) CancelSynchronousIo(thread);
	}

	if (proc) {
		if (WaitForSingleObject(proc, 1000) == WAIT_TIMEOUT) {
			TerminateProcess(proc, 0);
			WaitForSingleObject(proc, 1000);
		}
	}
	if (thread) {
		WaitForSingleObject(thread, 2000);
	}

	{
		std::lock_guard<std::mutex> lock(handleMutex);
		if (hProcess) { CloseHandle(hProcess); hProcess = nullptr; }
		if (hReadThread) { CloseHandle(hReadThread); hReadThread = nullptr; }
		if (hStdinWrite) { CloseHandle(hStdinWrite); hStdinWrite = nullptr; }
		if (hStdoutRead) { CloseHandle(hStdoutRead); hStdoutRead = nullptr; }
		isConnected = false;
	}
}

void DriverBridge::SendCommand(const std::string& command) {
	std::lock_guard<std::mutex> lock(handleMutex);
	if (!hStdinWrite || !isRunning) return;

	std::string line = command + "\n";
	DWORD written;
	WriteFile(hStdinWrite, line.c_str(), (DWORD)line.size(), &written, nullptr);
}

DWORD WINAPI DriverBridge::ReadThreadProc(LPVOID param) {
	DriverBridge* bridge = (DriverBridge*)param;
	bridge->ReadLoop();
	return 0;
}

void DriverBridge::ReadLoop() {
	char buffer[4096];
	DWORD bytesRead;
	std::string lineBuffer;
	HANDLE outRead = nullptr;
	{
		std::lock_guard<std::mutex> lock(handleMutex);
		outRead = hStdoutRead;
	}
	if (!outRead) return;

	while (isRunning) {
		if (!ReadFile(outRead, buffer, sizeof(buffer) - 1, &bytesRead, nullptr) || bytesRead == 0) {
			DWORD err = GetLastError();
			if (isRunning) {
				DebugLog("BRIDGE", "ReadFile from service stopped (bytes=%lu, error=0x%08X). Pipe closed.",
					(unsigned long)bytesRead, err);
			}
			break;
		}

		buffer[bytesRead] = '\0';
		lineBuffer += buffer;
		if (lineBuffer.size() > 65536) {
			size_t lastNl = lineBuffer.rfind('\n');
			if (lastNl != std::string::npos) lineBuffer.erase(0, lastNl + 1);
			else lineBuffer.clear();
		}

		size_t pos;
		while ((pos = lineBuffer.find('\n')) != std::string::npos) {
			std::string line = lineBuffer.substr(0, pos);
			if (!line.empty() && line.back() == '\r') {
				line.pop_back();
			}
			lineBuffer = lineBuffer.substr(pos + 1);

			ParseStatusLine(line);

			bool isPosStatus = (line.find("[STATUS] POS ") != std::string::npos);

			if (!isPosStatus) {

				DebugLogRaw("SVC", line);

				std::lock_guard<std::mutex> lock(logMutex);
				logLines.push_back(line);
				if ((int)logLines.size() > MAX_LOG_LINES) {
					logLines.erase(logLines.begin());
				}
			}
		}
	}

	HANDLE proc = nullptr;
	{
		std::lock_guard<std::mutex> lock(handleMutex);
		proc = hProcess;
	}
	if (proc != nullptr) {
		DWORD exitCode = 0;
		if (GetExitCodeProcess(proc, &exitCode) && exitCode != STILL_ACTIVE) {
			DebugLog("BRIDGE", "Service process exited with code %lu (0x%08X)",
				(unsigned long)exitCode, (unsigned long)exitCode);
		}
	}

	isRunning = false;
	isConnected = false;

	DebugLog("BRIDGE", "Bridge marked stopped - Start() can relaunch the service now.");
}

DriverBridge::TabletInfo DriverBridge::GetTabletInfo() {
	std::lock_guard<std::mutex> lock(tabletInfoMutex);
	return tabletInfo;
}

void DriverBridge::ParseStatusLine(const std::string& line) {

	const char* s   = line.c_str();
	const char* end = s + line.size();

	const char* tag = strstr(s, "[STATUS]");
	if (!tag) return;
	const char* p = tag + 8;
	while (p < end && *p == ' ') ++p;

	auto match = [&](const char* prefix, size_t prefixLen) -> bool {
		if ((size_t)(end - p) < prefixLen) return false;
		if (memcmp(p, prefix, prefixLen) != 0) return false;
		p += prefixLen;
		while (p < end && *p == ' ') ++p;
		return true;
	};

	if (match("TABLET_STATE", 12)) {
		tabletConnected.store(atoi(p) > 0);
		return;
	}
	if (match("TABLET", 6)) {
		std::lock_guard<std::mutex> lock(tabletInfoMutex);
		tabletInfo.name.assign(p, (size_t)(end - p));
		return;
	}
	if (match("WACOM_DRIVERS", 13)) { wacomDriverMode.store(atoi(p) > 0); return; }
	if (match("WIDTH", 5))         { std::lock_guard<std::mutex> lock(tabletInfoMutex); tabletInfo.width  = (float)atof(p); return; }
	if (match("HEIGHT", 6))        { std::lock_guard<std::mutex> lock(tabletInfoMutex); tabletInfo.height = (float)atof(p); return; }
	if (match("MAX_X", 5))         { std::lock_guard<std::mutex> lock(tabletInfoMutex); tabletInfo.maxX   = atoi(p); return; }
	if (match("MAX_Y", 5))         { std::lock_guard<std::mutex> lock(tabletInfoMutex); tabletInfo.maxY   = atoi(p); return; }
	if (match("MAX_PRESSURE", 12)) { std::lock_guard<std::mutex> lock(tabletInfoMutex); tabletInfo.maxPressure = atoi(p); return; }

	if (match("LATENCY", 7)) {

		if (shmemActive) return;
		float avg = 0, p99 = 0, mx = 0;
		int samples = 0;
		if (sscanf_s(p, "%f %f %f %d", &avg, &p99, &mx, &samples) >= 3) {
			latencyAvgMs.store(avg);
			latencyP99Ms.store(p99);
			latencyMaxMs.store(mx);
			latencySamples.store(samples);
		}
		return;
	}

	if (match("PRESET", 6)) {
		int v = atoi(p);
		if (v >= 1 && v <= 9) pendingPreset.store(v);
		return;
	}

	if (match("POS", 3)) {

		if (shmemActive) return;
		float px = 0, py = 0, pp = 0, phz = 0;
		if (sscanf_s(p, "%f %f %f %f", &px, &py, &pp, &phz) >= 2) {
			penX.store(px);
			penY.store(py);
			penPressure.store(pp);
			if (phz > 0.1f) penHz.store(phz);
			penActive.store(true);
			lastPenReportMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());

			{
				std::lock_guard<std::mutex> lock(trailMutex);
				TrailPoint tp;
				tp.x = px; tp.y = py; tp.pressure = pp; tp.age = 0;
				trail.push_back(tp);
				if ((int)trail.size() > MAX_TRAIL)
					trail.erase(trail.begin());
			}
		}
		return;
	}
}

std::vector<std::string> DriverBridge::GetLogLines() {
	std::lock_guard<std::mutex> lock(logMutex);
	return logLines;
}

void DriverBridge::ClearLog() {
	std::lock_guard<std::mutex> lock(logMutex);
	logLines.clear();
}

void DriverBridge::PollShmem() {
	if (!shmem) shmem = new StatusSharedReader();

	if (!shmem->IsActive()) {

		if (!shmem->TryOpen()) {
			shmemActive = false;
			return;
		}
		shmemActive = true;
		DebugLog("BRIDGE", "shmem: opened, switching pen status to fast path");
	}

	float lastX = 0, lastY = 0, lastP = 0, lastHz = 0;
	bool anySample = false;

	int n = shmem->Drain([&](const AetherShared::PosSlot& s) {
		lastX = s.x;
		lastY = s.y;
		lastP = s.pressure;
		lastHz = s.hz;
		anySample = true;

		static int trailDecimator = 0;
		if ((trailDecimator++ & 3) == 0) {
			std::lock_guard<std::mutex> lock(trailMutex);
			TrailPoint tp;
			tp.x = s.x; tp.y = s.y; tp.pressure = s.pressure; tp.age = 0;
			trail.push_back(tp);
			if ((int)trail.size() > MAX_TRAIL) trail.erase(trail.begin());
		}
	});

	if (anySample) {
		penX.store(lastX);
		penY.store(lastY);
		penPressure.store(lastP);
		if (lastHz > 0.1f) penHz.store(lastHz);
		penActive.store(true);
			lastPenReportMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	}
	(void)n;

	AetherShared::LatencyBlock lb{};
	if (shmem->ReadLatency(lb) && lb.samples > 0) {
		latencyAvgMs.store(lb.avgMs);
		latencyP99Ms.store(lb.p99Ms);
		latencyMaxMs.store(lb.maxMs);
		latencySamples.store(lb.samples);
	}
}
