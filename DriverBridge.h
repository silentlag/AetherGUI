#pragma once
#include "Framework.h"
#include <cstdio>
#include <chrono>
#include <cstdarg>

class DriverBridge {
public:
	HANDLE hProcess = nullptr;
	HANDLE hStdinWrite = nullptr;
	HANDLE hStdoutRead = nullptr;
	HANDLE hReadThread = nullptr;
	std::mutex handleMutex;

	std::atomic<bool> isRunning{false};
	std::atomic<bool> isConnected{false};
	std::atomic<bool> tabletConnected{false};
	std::atomic<bool> wacomDriverMode{false};	// service detected the "Wacom drivers installed" device mode

	std::mutex logMutex;
	std::vector<std::string> logLines;
	static const int MAX_LOG_LINES = 500;

	std::mutex debugLogMutex;
	FILE* debugLogFile = nullptr;
	bool debugLogOpened = false;
	std::wstring debugLogPath;

	struct TabletInfo {
		std::string name = "Not connected";
		float width = 0;
		float height = 0;
		int maxX = 0;
		int maxY = 0;
		int maxPressure = 0;
	};
	TabletInfo GetTabletInfo();

	std::atomic<float> penX{0};
	std::atomic<float> penY{0};
	std::atomic<float> penPressure{0};
	std::atomic<float> penHz{0};
	std::atomic<int> pendingPreset{0};	// service relayed a Preset hotkey, GUI applies it on Tick
	std::atomic<bool> penActive{false};
	std::atomic<long long> lastPenReportMs{ 0 };
	// reports may stop when the pen leaves the tablet - "active" means a
	// report within the last second, otherwise the GUI would render at full
	// rate forever after the first hover
	bool PenActiveNow() const {
		long long last = lastPenReportMs.load();
		if (!last) return false;
		auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		return (nowMs - last) < 1000;
	}

	std::atomic<float> latencyAvgMs{0};
	std::atomic<float> latencyP99Ms{0};
	std::atomic<float> latencyMaxMs{0};
	std::atomic<int>   latencySamples{0};

	struct TrailPoint { float x, y; float pressure; float age; };
	std::mutex trailMutex;
	std::vector<TrailPoint> trail;
	static const int MAX_TRAIL = 512;

	DriverBridge();
	~DriverBridge();

	bool Start(const std::wstring& exePath, const std::string& configFile = "init.cfg");

	void Stop();

	void SendCommand(const std::string& command);

	std::vector<std::string> GetLogLines();

	void ClearLog();

	void OpenDebugLog();

	void CloseDebugLog();
	void OpenDebugLogLocked();

	void DebugLog(const char* tag, const char* fmt, ...);

	void DebugLogRaw(const char* tag, const std::string& line);

	const std::wstring& GetDebugLogPath() const { return debugLogPath; }

	void PollShmem();

private:
	static DWORD WINAPI ReadThreadProc(LPVOID param);
	void ReadLoop();

	void ParseStatusLine(const std::string& line);

	class StatusSharedReader* shmem = nullptr;
	bool shmemActive = false;
	std::mutex tabletInfoMutex;
	TabletInfo tabletInfo;
};
