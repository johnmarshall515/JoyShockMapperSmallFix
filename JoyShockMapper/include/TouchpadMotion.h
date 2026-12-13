#pragma once
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>

// Per-controller helper for TouchpadMode::MOUSE.
//
// One finger, in this order:
//   1. Rest gate: a finger resting on the pad still reports tiny coordinate changes. Movement is held back until the
//      finger has really travelled more than a small radius, then everything held is released at once, so nothing is
//      lost. When the finger has stopped moving for a moment the gate closes again.
//   2. Smoothing: JSM is polled faster than the touchpad reports, and over Bluetooth the reports also arrive in
//      bursts with gaps of ten milliseconds or more. Between reports the cursor keeps moving at the finger's recent
//      speed, for as long as this connection's gaps have shown to be normal, and the next real movement has that
//      already-given amount taken out. The cursor never lags the plain method and never moves backwards to correct
//      itself. The only cost is that when the finger stops, the cursor can have run ahead by as much as it moves in
//      one normal gap.
//   3. Trackpad response (optional): a speed-dependent gain ported from libinput's touchpad acceleration curve (the
//      same one PadForge's "Trackpad" mode uses). Slow movement is scaled down for fine control and fast flicks are
//      scaled up, so a flick can cross the screen.
//
// Two fingers scroll. twoFingers() returns the scroll distance in notches (fractions included) and tracks the scroll
// speed, so that when the fingers lift the scroll can coast to a stop like a laptop trackpad's inertia.
class TouchpadMotion
{
public:
	using Clock = std::chrono::steady_clock;

	struct Move
	{
		float x = 0.f;
		float y = 0.f;
	};

	struct Options
	{
		bool smoothing = true;
		float restRadius = 0.f;          // touchpad units; 0 turns the rest gate off
		bool trackpad = false;           // libinput-style speed-dependent gain
		float trackpadThreshold = 130.f; // mm per second where the gain starts to rise
		float padWidthUnits = 1920.f;    // the touchpad's width in the same units as the movement
		float padWidthMm = 69.f;         // and in millimetres
		float bridgeLimit = 0.025f;      // seconds: the longest movement is carried on without new data
	};

	// Set once at startup (JSM_TOUCH_STATS) to print how regularly the touchpad reports.
	static inline bool statsEnabled = false;

	// dx and dy are the finger's movement since the previous tick (0 when no new data arrived).
	// Returns the movement to apply this tick.
	Move oneFinger(float dx, float dy, Clock::time_point now, const Options &options)
	{
		endScroll(now);
		coasting = false;
		bridgeCeiling = options.bridgeLimit;
		const Move step = restGate(dx, dy, now, options.restRadius);
		Move out = advance(step, now, options.smoothing);
		if (options.trackpad && interval > 0.f && (out.x != 0.f || out.y != 0.f)) // no gain until a speed is known
		{
			const float gain = trackpadGain(std::hypot(velX, velY), options);
			out.x *= gain;
			out.y *= gain;
		}
		if (statsEnabled)
			recordTick(out, now);
		return out;
	}

	// Two-finger scroll. dy is the average vertical movement of the two fingers since the last tick, in the same
	// units as padHeight. Returns the scroll distance for this tick in notches, fractions included; positive means
	// the fingers moved down (with a positive notchesPerHeight). A negative notchesPerHeight reverses the direction.
	float twoFingers(float dy, float padHeight, float notchesPerHeight, Clock::time_point now)
	{
		stopCursor();
		coasting = false;
		pendingCoast = false;
		scrollActive = true;
		const float notches = padHeight > 0.f ? dy / padHeight * notchesPerHeight : 0.f;
		const float dt = speedClockRunning ? seconds(now - speedTick) : 0.f;
		speedTick = now;
		speedClockRunning = true;
		speedSum = speedSum * std::exp(-dt / SPEED_MEMORY) + notches;
		return notches;
	}

	// Called every tick while no finger is down. Returns the scroll distance for this tick in notches while a scroll
	// that was in progress when the fingers lifted coasts to a stop. inertia is the time constant of the slowdown in
	// seconds; 0 turns inertia off.
	float fingersUp(Clock::time_point now, float inertia)
	{
		stopCursor();
		endScroll(now);
		speedClockRunning = false;
		if (pendingCoast)
		{
			pendingCoast = false;
			if (inertia > 0.f && seconds(now - pendingTime) <= COAST_START_WINDOW && std::fabs(coastSpeed) >= COAST_MIN_SPEED)
			{
				coasting = true;
				coastTick = now;
			}
		}
		if (!coasting)
			return 0.f;
		const float dt = seconds(now - coastTick);
		coastTick = now;
		const float fade = std::exp(-dt / inertia);
		const float distance = coastSpeed * inertia * (1.f - fade); // exactly the distance covered in dt
		coastSpeed *= fade;
		if (std::fabs(coastSpeed) < COAST_STOP_SPEED)
			coasting = false;
		return distance;
	}

	// Whole notches out of a scroll distance, carrying the fraction over to the next tick.
	int wholeNotches(float notches)
	{
		wholeCarry += notches;
		const int whole = static_cast<int>(std::trunc(wholeCarry));
		wholeCarry -= static_cast<float>(whole);
		return whole;
	}

	// Smooth scrolling: the same, in 120ths of a notch, which is the smallest step a Windows mouse wheel event takes.
	int smoothUnits(float notches)
	{
		unitCarry += notches * 120.f;
		const int whole = static_cast<int>(std::trunc(unitCarry));
		unitCarry -= static_cast<float>(whole);
		return whole;
	}

	void stopCursor()
	{
		resetPrediction();
		gateOpen = false;
		holdX = holdY = leakX = leakY = 0.f;
		gateClockRunning = false;
	}

	void lift()
	{
		stopCursor();
		scrollActive = pendingCoast = coasting = false;
		speedSum = coastSpeed = 0.f;
		speedClockRunning = false;
		wholeCarry = unitCarry = 0.f;
	}

	// libinput's touchpad_accel_profile_linear, normalised so the plateau (normal-speed movement) is exactly 1.
	// Below about 7 mm/s the cursor moves slower than the finger (down to a third); above the threshold it speeds up
	// to about 5.3x at four times the threshold.
	static float trackpadGain(float unitsPerSecond, const Options &options)
	{
		const float baseline = 0.9f;
		const float threshold = options.trackpadThreshold > 0.f ? options.trackpadThreshold : 130.f;
		const float mmPerSecond = options.padWidthUnits > 0.f
		                            ? unitsPerSecond / options.padWidthUnits * options.padWidthMm
		                            : 0.f;
		float factor;
		if (mmPerSecond < 7.f)
			factor = std::min(baseline, 0.1f * mmPerSecond + 0.3f);
		else if (mmPerSecond < threshold)
			factor = baseline;
		else
		{
			const float capped = std::min(mmPerSecond, threshold * 4.f);
			factor = 0.0025f * (capped / threshold) * (capped - threshold) + baseline;
		}
		return factor / baseline;
	}

private:
	// Seconds without new data after which the finger counts as paused.
	static constexpr float MAX_GAP = 0.08f;
	// After this long without new data a prediction is forgotten instead of being taken out of the next report.
	static constexpr float FORGET_AFTER = 0.05f;
	// How strongly each new speed measurement replaces the running one.
	static constexpr float VELOCITY_BLEND = 0.35f;
	static constexpr float INTERVAL_BLEND = 0.2f;
	// How long past the usual step interval movement is predicted, at least.
	static constexpr float PREDICT_WINDOW = 1.25f;
	// How fast the longest recent gap is forgotten. (The longest movement is carried on without new data is
	// Options::bridgeLimit; PadForge uses 25 ms.)
	static constexpr float GAP_FORGET = 0.01f;
	// A last step smaller than this (touchpad units) is not treated as deliberate movement, so it is not carried on.
	static constexpr float REAL_MOTION_STEP = 2.f;
	// Rest gate: how quickly net movement is forgotten, and the fraction of the radius below which the finger counts
	// as resting again.
	static constexpr float REST_MEMORY = 0.12f;
	static constexpr float REST_RELEASE = 0.5f;
	// Scroll speed is averaged over this many seconds. Inertia starts only if the fingers lift within
	// COAST_START_WINDOW of the scroll ending and the speed (notches per second) is at least COAST_MIN_SPEED, and ends
	// below COAST_STOP_SPEED.
	static constexpr float SPEED_MEMORY = 0.05f;
	static constexpr float COAST_START_WINDOW = 0.1f;
	static constexpr float COAST_MIN_SPEED = 3.f;
	static constexpr float COAST_STOP_SPEED = 0.5f;

	static float seconds(Clock::duration d)
	{
		return std::chrono::duration<float>(d).count();
	}

	// Real movement arrived on one axis. Returns what still has to be moved after taking out what was already given
	// ahead of time. Never negative for forward movement: if more was given than arrived, the surplus is kept and
	// counted against the next prediction instead of moving the cursor backwards.
	static float settle(float real, float &predicted)
	{
		if (predicted != 0.f && (real > 0.f) == (predicted > 0.f) && real != 0.f)
		{
			if (std::fabs(real) >= std::fabs(predicted))
			{
				const float out = real - predicted;
				predicted = 0.f;
				return out;
			}
			predicted -= real; // given too much already: hold the surplus, move nothing now
			return 0.f;
		}
		const float out = real - predicted; // no prediction, or the finger reversed: a genuine correction
		predicted = 0.f;
		return out;
	}

	Move restGate(float dx, float dy, Clock::time_point now, float radius)
	{
		if (radius <= 0.f)
			return { dx, dy };
		const float dt = gateClockRunning ? seconds(now - gateTick) : 0.f;
		gateTick = now;
		gateClockRunning = true;
		const float keep = std::max(0.f, 1.f - dt / REST_MEMORY);
		leakX = leakX * keep + dx;
		leakY = leakY * keep + dy;

		if (!gateOpen)
		{
			holdX += dx;
			holdY += dy;
			if (std::hypot(holdX, holdY) < radius)
				return {};
			gateOpen = true; // the finger really moved: release everything held
			const Move out{ holdX, holdY };
			holdX = holdY = 0.f;
			return out;
		}
		if (std::hypot(leakX, leakY) < radius * REST_RELEASE)
		{
			gateOpen = false; // movement has died down: resting again
			holdX = dx;
			holdY = dy;
			leakX = leakY = 0.f;
			resetPrediction();
			return {};
		}
		return { dx, dy };
	}

	void resetPrediction()
	{
		tracking = false;
		predX = predY = velX = velY = lastDx = lastDy = interval = recentMaxGap = 0.f;
	}

	// How long movement is predicted without new data: at least a little past the usual step interval, and for
	// deliberate movement as long as the longest recent gap, up to the bridge limit.
	float holdWindow() const
	{
		const float usual = interval * PREDICT_WINDOW;
		if (std::hypot(lastDx, lastDy) < REAL_MOTION_STEP)
			return usual;
		return std::min(std::max(usual, 1.15f * recentMaxGap), std::max(usual, bridgeCeiling));
	}

	Move advance(Move step, Clock::time_point now, bool smoothing)
	{
		const float tick = tracking ? seconds(now - lastTick) : 0.f;
		lastTick = now;
		if (!tracking)
		{
			tracking = true;
			lastChange = now;
			return step; // first sample: nothing to predict from yet
		}

		if (step.x != 0.f || step.y != 0.f)
		{
			const float gap = seconds(now - lastChange);
			lastChange = now;
			const Move out{ settle(step.x, predX), settle(step.y, predY) };
			if (statsEnabled && gap > 0.f)
				recordGap(gap);
			if (gap <= 0.f || gap > MAX_GAP)
			{
				// A pause, or the first movement after one: no usable speed.
				interval = recentMaxGap = 0.f;
				velX = velY = 0.f;
				lastDx = lastDy = 0.f;
				return out;
			}
			const float sx = step.x / gap;
			const float sy = step.y / gap;
			if (interval > 0.f)
			{
				velX += (sx - velX) * VELOCITY_BLEND;
				velY += (sy - velY) * VELOCITY_BLEND;
				interval += (gap - interval) * INTERVAL_BLEND;
				recentMaxGap += (interval - recentMaxGap) * GAP_FORGET;
				recentMaxGap = std::max(recentMaxGap, gap);
			}
			else
			{
				velX = sx;
				velY = sy;
				interval = recentMaxGap = gap;
			}
			lastDx = step.x;
			lastDy = step.y;
			return out;
		}

		// No new data this tick.
		const float since = seconds(now - lastChange);
		if (smoothing && interval > 0.f && since <= holdWindow())
		{
			const Move predicted{ velX * tick, velY * tick };
			predX += predicted.x;
			predY += predicted.y;
			return predicted;
		}
		// Past the hold window: stop predicting, but keep what was already given on record for a while, because a
		// late report still contains that movement and must have it taken out. After a real pause it is forgotten, so
		// a stop is not followed by a surprise correction when the finger moves again.
		if (since > FORGET_AFTER)
			predX = predY = 0.f;
		if (since > MAX_GAP)
			velX = velY = 0.f;
		return {};
	}

	// The two-finger scroll ended (a finger lifted): remember its speed, so inertia can start if the other finger
	// lifts too.
	void endScroll(Clock::time_point now)
	{
		if (!scrollActive)
			return;
		scrollActive = false;
		const float dt = speedClockRunning ? seconds(now - speedTick) : 0.f;
		coastSpeed = speedSum * std::exp(-dt / SPEED_MEMORY) / SPEED_MEMORY;
		pendingCoast = true;
		pendingTime = now;
		speedSum = 0.f;
		speedClockRunning = false;
		wholeCarry = unitCarry = 0.f;
	}

	// --- diagnostics ---
	void recordGap(float gap)
	{
		statGapSum += gap;
		statGapMax = std::max(statGapMax, gap);
		++statChanges;
		const float ms = gap * 1000.f;
		++statBucket[ms <= 2.f ? 0 : ms <= 4.f ? 1 : ms <= 6.f ? 2 : ms <= 8.f ? 3 : ms <= 12.f ? 4 : ms <= 20.f ? 5 : 6];
	}

	void recordTick(const Move &out, Clock::time_point now)
	{
		statBiggestStep = std::max(statBiggestStep, std::hypot(out.x, out.y));
		if (statStart == Clock::time_point{})
			statStart = now;
		if (seconds(now - statStart) < 5.f)
			return;
		if (statChanges > 0)
		{
			std::cout << "[touchpad stats, 5 s] reports/s " << static_cast<int>(statChanges / 5)
			          << " | gap between reports (ms): avg " << statGapSum / static_cast<float>(statChanges) * 1000.f
			          << ", longest " << statGapMax * 1000.f << " | how many: <=2 ms " << statBucket[0] << ", <=4 "
			          << statBucket[1] << ", <=6 " << statBucket[2] << ", <=8 " << statBucket[3] << ", <=12 "
			          << statBucket[4] << ", <=20 " << statBucket[5] << ", more " << statBucket[6]
			          << " | biggest single move " << statBiggestStep << "\n";
		}
		statGapSum = statGapMax = statBiggestStep = 0.f;
		statChanges = 0;
		for (int &b : statBucket)
			b = 0;
		statStart = now;
	}

	// rest gate
	bool gateOpen = false;
	bool gateClockRunning = false;
	Clock::time_point gateTick{};
	float holdX = 0.f, holdY = 0.f; // movement held back while the finger rests
	float leakX = 0.f, leakY = 0.f; // recent net movement, fading over REST_MEMORY

	// smoothing and speed
	bool tracking = false;
	Clock::time_point lastChange{};
	Clock::time_point lastTick{};
	float velX = 0.f, velY = 0.f;     // finger speed, in movement units per second
	float lastDx = 0.f, lastDy = 0.f; // the last real step
	float predX = 0.f, predY = 0.f;   // movement already given ahead of the real data
	float interval = 0.f;             // usual time between steps, in seconds
	float recentMaxGap = 0.f;         // the longest recent time between steps, fading slowly
	float bridgeCeiling = 0.025f;     // Options::bridgeLimit as last given

	// scroll
	bool scrollActive = false;
	bool speedClockRunning = false;
	Clock::time_point speedTick{};
	float speedSum = 0.f; // recent scroll distance in notches, fading over SPEED_MEMORY
	bool pendingCoast = false;
	Clock::time_point pendingTime{};
	bool coasting = false;
	Clock::time_point coastTick{};
	float coastSpeed = 0.f; // notches per second
	float wholeCarry = 0.f;
	float unitCarry = 0.f;

	// diagnostics
	Clock::time_point statStart{};
	float statGapSum = 0.f, statGapMax = 0.f, statBiggestStep = 0.f;
	int statChanges = 0;
	int statBucket[7] = {};
};
