#pragma once

#include <string>
#include <vector>

#include "USBDevice.h"
#include "HIDDevice.h"
#include "TabletSettings.h"
#include "TabletFilterSmoothing.h"
#include "TabletFilterNoiseReduction.h"
#include "TabletFilterReconstructor.h"
#include "TabletFilterTemporalResampler.h"
#include "TabletFilterAetherSmooth.h"
#include "TabletFilterJitterStabilizer.h"
#include "TabletFilterLazyMouse.h"
#include "TabletFilterTrace.h"
#include "TabletFilterPlugin.h"
#include "TabletBenchmark.h"
#include "Vector2D.h"

using namespace std;

class Tablet {
public:

	USBDevice * usbDevice;
	HIDDevice * hidDevice;
	HIDDevice * hidDevice2;
	int usbPipeId;

	enum TabletButtons {
		Button1, Button2, Button3, Button4,
		Button5, Button6, Button7, Button8
	};

	enum TabletPacketState {
		PacketPositionInvalid = 0,
		PacketValid = 1,
		PacketInvalid = 2
	};

#pragma pack(1)
	struct {
		BYTE reportId;
		BYTE buttons;
		UINT x;
		UINT y;
		UINT pressure;
		UINT z;
	} reportData;

	struct {
		bool isValid;
		BYTE buttons;
		Vector2D position;
		double pressure;
		double z;
	} state;

	TabletSettings settings;

	TabletFilterSmoothing smoothing;

	TabletFilterNoiseReduction noise;

	TabletFilterReconstructor reconstructor;

	TabletFilterTemporalResampler temporal;

	TabletFilterAetherSmooth aetherSmooth;


	TabletFilterJitterStabilizer jitterStabilizer;

	TabletFilterLazyMouse lazyMouse;

	TabletFilterTrace trace;

	bool pressureCurveEnabled;
	double pressureExponent;
	double pressureMin;
	double pressureMax;

	std::vector<TabletFilterPlugin*> pluginFilters;

	TabletFilter *filterTimed[10];
	int filterTimedCount;

	TabletFilter *filterPacket[32];
	int filterPacketCount;

	TabletBenchmark benchmark;

	BYTE buttonMap[16];

	string name = "Unknown";
	bool isOpen;
	// raw bytes of the last report (for the DebugReports console dump)
	unsigned char lastReport[64] = { 0 };
	int lastReportLen = 0;
	bool debugEnabled;
	int skipPackets;

	int tipDownCounter;

	bool digitizerFallback = false;

	bool digitizerDiagLogged = false;
	bool digitizerFirstValidLogged = false;
	int  digitizerParseFailCount = 0;

	vector<vector<BYTE>> initFeatureReports;
	vector<vector<BYTE>> initOutputReports;
	BYTE *initFeature;
	int initFeatureLength;
	BYTE *initReport;
	int initReportLength;
	int initStringIds[8];
	int initStringCount;

	Tablet(string usbGUID, int stringId, string stringMatch);
	Tablet(USHORT vendorId, USHORT productId, USHORT usagePage, USHORT usage, int inputReportLength = 0, int stringId = 0, string stringMatch = "", int stringId2 = 0, string stringMatch2 = "", int interfaceNumber = -1);
	Tablet();
	~Tablet();

	void ResetPacketFilters();
	void ClearPluginFilters();
	int LoadPluginFilters(const std::wstring& pluginDirectory);
	void ReloadPluginFilters(const std::wstring& pluginDirectory);

	bool Init();
	bool IsConfigured();

	void EnableDigitizerFallback();
	void PushPluginUnitScales();

	int ProcessReport(UCHAR *buffer, int reportLen);
	bool Write(void *buffer, int length);
	bool Read(void *buffer, int length, bool logDebug = false);
	void CloseDevice();
	bool ReopenDevice();

};
