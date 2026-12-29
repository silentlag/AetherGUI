#pragma once
#include "Tablet.h"

typedef struct {
	double x;
	double y;
	double width;
	double height;
} Area;

class ScreenMapper {
public:
	Tablet * tablet;
	Area areaTablet;
	Area areaScreen;
	Area areaVirtualScreen;
	bool areaClipping;
	bool areaLimiting;
	double rotationMatrix[4];
	double invAreaTabletW = 1.0 / 80.0;
	double invAreaTabletH = 1.0 / 45.0;

	ScreenMapper(Tablet *t);
	void SetRotation(double angle);
	void RefreshVirtualScreen();
	void UpdateAreaTabletCache();
	void ClampScreenAreaToVirtualScreen(bool refreshVirtualScreen = true);
	bool GetRotatedTabletPosition(double *x, double *y);
	bool GetScreenPosition(double *x, double *y);
};
