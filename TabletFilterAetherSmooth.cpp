#include "stdafx.h"
#include "TabletFilterAetherSmooth.h"

#define LOG_MODULE "AetherSmooth"
#include "Logger.h"

TabletFilterAetherSmooth::TabletFilterAetherSmooth() {

	flowFirstTime = true;
	velocity = 0;

	isFirstReport = true;

	enableSmoothing = true;
	stability = 1.0;
	speedSensitivity = 0.015;

	enableRadialFollow = true;
	radialInner = 0.5;
	radialOuter = 3.0;

	enableDebounce = false;
	debounceMs = 5.0;

	enableRhythmFlow = false;
	rhythmStrength = 0.35;
	rhythmTurnRelease = 0.75;
	rhythmJitter = 0.18;
	rhythmFirstTime = true;

	enablePressureGate = false;
	pressureGateAmount = 0.7;
	pressureGate = 0.0;

	lastTime = std::chrono::high_resolution_clock::now();
	debounceTime = std::chrono::high_resolution_clock::now();
}

TabletFilterAetherSmooth::~TabletFilterAetherSmooth() {
}

void TabletFilterAetherSmooth::Reset(Vector2D pos) {
	lastPos.Set(pos);
	lastSmoothedPos.Set(pos);
	prevProcessedPos.Set(pos);
	debouncePos.Set(pos);
	position.Set(pos);
	target.Set(pos);
	velocity = 0;
	isFirstReport = true;
	AdaptiveFlowReset(pos);
	RhythmFlowReset(pos);
	lastTime = std::chrono::high_resolution_clock::now();
	debounceTime = std::chrono::high_resolution_clock::now();
}

void TabletFilterAetherSmooth::SetTarget(Vector2D vector, double h) {
	target.x = vector.x;
	target.y = vector.y;
	z = h;
}

void TabletFilterAetherSmooth::SetReportState(BYTE buttons, double pressure, double hoverDistance) {
	(void)buttons; (void)hoverDistance;

	if (pressure < 0.0) pressure = 0.0;
	if (pressure > 1.0) pressure = 1.0;
	pressureGate = pressure;
}

void TabletFilterAetherSmooth::SetPosition(Vector2D vector, double h) {
	position.x = vector.x;
	position.y = vector.y;
	z = h;
}

bool TabletFilterAetherSmooth::GetPosition(Vector2D *outputVector) {
	outputVector->x = position.x;
	outputVector->y = position.y;
	return true;
}

double TabletFilterAetherSmooth::CalculateAlpha(double dt, double fc) {
	double tau = 1.0 / (2.0 * M_PI * fc);
	return 1.0 / (1.0 + tau / dt);
}

void TabletFilterAetherSmooth::AdaptiveFlowReset(Vector2D pos) {
	xPrev.Set(pos);
	dxPrev.x = 0;
	dxPrev.y = 0;
	flowFirstTime = true;
}

void TabletFilterAetherSmooth::RhythmFlowReset(Vector2D pos) {
	rhythmPos.Set(pos);
	rhythmPrevRaw.Set(pos);
	rhythmPrevVelocity.x = 0;
	rhythmPrevVelocity.y = 0;
	rhythmFirstTime = true;
}

Vector2D TabletFilterAetherSmooth::AdaptiveFlow(Vector2D x, double dt, double minCutoff, double beta, double dCutoff) {
	if (flowFirstTime) {
		xPrev.Set(x);
		dxPrev.x = 0;
		dxPrev.y = 0;
		flowFirstTime = false;
		return x;
	}

	if (dt <= 0) return xPrev;

	Vector2D dx;
	dx.x = (x.x - xPrev.x) / dt;
	dx.y = (x.y - xPrev.y) / dt;

	double alphaD = CalculateAlpha(dt, dCutoff);
	Vector2D dxFiltered;
	dxFiltered.x = alphaD * dx.x + (1.0 - alphaD) * dxPrev.x;
	dxFiltered.y = alphaD * dx.y + (1.0 - alphaD) * dxPrev.y;
	dxPrev.Set(dxFiltered);

	velocity = dxFiltered.Length();

	double cutoff = minCutoff + beta * velocity;

	double alpha = CalculateAlpha(dt, cutoff);
	Vector2D xFiltered;
	xFiltered.x = alpha * x.x + (1.0 - alpha) * xPrev.x;
	xFiltered.y = alpha * x.y + (1.0 - alpha) * xPrev.y;
	xPrev.Set(xFiltered);

	return xFiltered;
}

Vector2D TabletFilterAetherSmooth::RhythmFlow(Vector2D x, Vector2D raw, double dt) {
	if (rhythmFirstTime || dt <= 0) {
		rhythmPos.Set(x);
		rhythmPrevRaw.Set(raw);
		rhythmPrevVelocity.x = 0;
		rhythmPrevVelocity.y = 0;
		rhythmFirstTime = false;
		return x;
	}

	Vector2D rawVelocity;
	rawVelocity.x = (raw.x - rhythmPrevRaw.x) / dt;
	rawVelocity.y = (raw.y - rhythmPrevRaw.y) / dt;

	double speed = rawVelocity.Length();
	double prevSpeed = rhythmPrevVelocity.Length();

	double turn = 0;
	if (speed > 0.0001 && prevSpeed > 0.0001) {
		double dot = (rawVelocity.x * rhythmPrevVelocity.x + rawVelocity.y * rhythmPrevVelocity.y) / (speed * prevSpeed);
		if (dot < -1.0) dot = -1.0;
		if (dot > 1.0) dot = 1.0;
		turn = (1.0 - dot) * 0.5;
	}

	double speedRelease = speed / 160.0;
	if (speedRelease < 0) speedRelease = 0;
	if (speedRelease > 1) speedRelease = 1;

	double accelRelease = fabs(speed - prevSpeed) / 220.0;
	if (accelRelease < 0) accelRelease = 0;
	if (accelRelease > 1) accelRelease = 1;

	double release = speedRelease * 0.45 + turn * rhythmTurnRelease + accelRelease * 0.20;
	if (release < 0) release = 0;
	if (release > 1) release = 1;

	double calm = rhythmStrength * (1.0 - release);
	double rawStep = raw.Distance(rhythmPrevRaw);
	if (rhythmJitter > 0.0001 && rawStep < rhythmJitter) {
		double jitterHold = 1.0 - (rawStep / rhythmJitter);
		calm += jitterHold * 0.55;
	}

	if (calm < 0) calm = 0;
	if (calm > 0.92) calm = 0.92;

	double response = 1.0 - calm;
	Vector2D output;
	output.x = rhythmPos.x + (x.x - rhythmPos.x) * response;
	output.y = rhythmPos.y + (x.y - rhythmPos.y) * response;

	rhythmPos.Set(output);
	rhythmPrevRaw.Set(raw);
	rhythmPrevVelocity.Set(rawVelocity);

	return output;
}

void TabletFilterAetherSmooth::Update() {

	auto now = std::chrono::high_resolution_clock::now();
	double dt;
	if (hasHostTiming) {

		dt = hostDtSec;
		if (dt <= 0 || dt > 0.1) dt = 0.001;
		lastTime = now;
	} else {
		dt = (now - lastTime).count() / 1000000000.0;
		lastTime = now;
		if (dt <= 0 || dt > 0.1) dt = 0.001;
	}

	Vector2D currentPos = target;

	if (isFirstReport) {
		Reset(currentPos);
		isFirstReport = false;
		position.Set(currentPos);
		return;
	}

	{
		double vMagInstant;
		if (hasHostTiming) {
			vMagInstant = hostRawSpeed;
		} else {
			double vdx = (currentPos.x - lastPos.x) / dt;
			double vdy = (currentPos.y - lastPos.y) / dt;
			vMagInstant = sqrt(vdx * vdx + vdy * vdy);
		}
		const double kAlpha = 0.4;
		velocity = velocity * (1.0 - kAlpha) + vMagInstant * kAlpha;
	}

	Vector2D processedPos = currentPos;

	if (enableSmoothing) {
		processedPos = AdaptiveFlow(processedPos, dt, stability, speedSensitivity, 1.0);
	}
	else {
		AdaptiveFlowReset(processedPos);
	}

	if (enableRadialFollow) {
		double dist = processedPos.Distance(lastSmoothedPos);
		double range = radialOuter - radialInner;
		double factor = 1.0;
		if (range > 0.0001) {
			factor = (dist - radialInner) / range;
		}
		if (factor < 0) factor = 0;
		if (factor > 1) factor = 1;

		factor = factor * factor * (3.0 - 2.0 * factor);

		processedPos.x = lastSmoothedPos.x + (processedPos.x - lastSmoothedPos.x) * factor;
		processedPos.y = lastSmoothedPos.y + (processedPos.y - lastSmoothedPos.y) * factor;
	}
	lastSmoothedPos.Set(processedPos);

	if (enableRhythmFlow) {
		processedPos = RhythmFlow(processedPos, currentPos, dt);
	}
	else {
		RhythmFlowReset(processedPos);
	}

	if (enableDebounce) {

		double drift = processedPos.Distance(debouncePos);
		if (drift >= debounceMs) {
			debouncePos.Set(processedPos);
		}
		else {
			processedPos.Set(debouncePos);
		}
	}
	else {
		debouncePos.Set(processedPos);
	}

	prevProcessedPos.Set(processedPos);
	lastPos.Set(currentPos);

	if (enablePressureGate && pressureGateAmount > 0.0001) {
		double passthrough = pressureGate * pressureGateAmount;
		if (passthrough < 0.0) passthrough = 0.0;
		if (passthrough > 1.0) passthrough = 1.0;
		processedPos.x = processedPos.x + (currentPos.x - processedPos.x) * passthrough;
		processedPos.y = processedPos.y + (currentPos.y - processedPos.y) * passthrough;
	}

	position.Set(processedPos);
}
