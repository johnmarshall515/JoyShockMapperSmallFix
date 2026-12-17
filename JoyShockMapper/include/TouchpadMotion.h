#pragma once
#include <algorithm>
#include <chrono>
#include <cmath>

// Per-controller helper for TouchpadMode::MOUSE.
//
// One finger, in this order:
//   1. Rest gate: a finger resting on the pad still reports tiny coordinate changes. Movement is held back until the
//      finger has really travelled more than a small radius, then everything held is released at once, so nothing is
//      lost. When the finger has stopped moving for a moment the gate closes again.
//   2. Smoothing, ported from PadForge's touchpad-to-mouse "ball": JSM is polled faster than the touchpad reports,
//      and over Bluetooth the reports also arrive in bursts. So the cursor is moved by the finger's recent SPEED (the
//      mean of the last ten step speeds) on every tick, not by the steps themselves, and that speed keeps driving the
//      cursor across a gap in the reports. Fast, deliberate movement is bridged for up to the bridge limit; slow,
//      jitter-scale movement only for a gap and a half, so a settling finger does not creep. The cursor can run on a
//      little when the finger stops, by at most the speed times the hold.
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

	// dx and dy are the finger's movement since the previous tick (0 when no new data arrived).
	// Returns the movement to apply this tick.
	Move oneFinger(float dx, float dy, Clock::time_point now, const Options &options)
	{
		endScroll(now);
		coasting = false;
		bridgeCeiling = options.bridgeLimit;
		const Move step = restGate(dx, dy, now, options.restRadius);
		const float minLiftSpeed = MIN_LIFT_WIDTHS_PER_SECOND * options.padWidthUnits;
		Move out = advance(step, now, options.smoothing, minLiftSpeed);
		if (options.trackpad && sampleCount > 0 && (out.x != 0.f || out.y != 0.f)) // no gain until a speed is known
		{
			const float gain = trackpadGain(std::hypot(velX, velY), options);
			out.x *= gain;
			out.y *= gain;
		}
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

	// For the touchpad recorder.
	bool isCoasting() const { return coasting; }
	bool coastIsPending() const { return pendingCoast; }
	float scrollCoastSpeed() const { return coastSpeed; }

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
	// The step speed is the mean of this many recent steps (PadForge and sc-controller use ten).
	static constexpr int SPEED_SAMPLES = 10;
	// The time between steps is clamped to this range, so one dropped report or a stall cannot turn a step into a spike
	// or a crawl.
	static constexpr float MIN_REPORT_SECONDS = 0.002f;
	static constexpr float MAX_REPORT_SECONDS = 0.030f;
	// Movement at or above this speed (pad widths per second; about 20 mm/s on a 69 mm pad) counts as deliberate and is
	// bridged for the full bridge limit. Slower, jitter-scale movement is bridged only for a gap and a half, at least
	// MIN_HOLD, which stops a settling fingertip from creeping.
	static constexpr float MIN_LIFT_WIDTHS_PER_SECOND = 0.286f;
	static constexpr float MIN_HOLD = 0.004f;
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
		velX = velY = intervalEma = 0.f;
		sampleCount = sampleNext = 0;
	}

	void pushSample(float vx, float vy)
	{
		samplesX[sampleNext] = vx;
		samplesY[sampleNext] = vy;
		sampleNext = (sampleNext + 1) % SPEED_SAMPLES;
		if (sampleCount < SPEED_SAMPLES)
			++sampleCount;
	}

	void meanSpeed()
	{
		float sx = 0.f, sy = 0.f;
		for (int i = 0; i < sampleCount; ++i)
		{
			sx += samplesX[i];
			sy += samplesY[i];
		}
		velX = sampleCount > 0 ? sx / static_cast<float>(sampleCount) : 0.f;
		velY = sampleCount > 0 ? sy / static_cast<float>(sampleCount) : 0.f;
	}

	Move advance(Move step, Clock::time_point now, bool smoothing, float minLiftSpeed)
	{
		const float tick = tracking ? seconds(now - lastTick) : 0.f;
		lastTick = now;
		if (!tracking)
		{
			tracking = true;
			lastReport = now;
			return step; // first sample: nothing to go on yet
		}

		const float ceiling = std::max(bridgeCeiling, MIN_HOLD);
		if (step.x != 0.f || step.y != 0.f)
		{
			const float interval = std::clamp(seconds(now - lastReport), MIN_REPORT_SECONDS, MAX_REPORT_SECONDS);
			intervalEma = intervalEma <= 0.f ? interval : 0.7f * intervalEma + 0.3f * interval;
			pushSample(step.x / interval, step.y / interval);
			lastReport = now;
			meanSpeed();
			return smoothing ? Move{ velX * tick, velY * tick } : step;
		}

		// No new data this tick. Keep going at the recent speed while the pad is only overdue, not while the finger
		// has stopped.
		if (velX != 0.f || velY != 0.f)
		{
			const float since = seconds(now - lastReport);
			const float speed = std::hypot(velX, velY);
			const float hold = speed >= minLiftSpeed
			                     ? ceiling
			                     : (intervalEma > 0.f ? std::clamp(intervalEma * 1.5f, MIN_HOLD, ceiling) : ceiling);
			if (since > hold)
			{
				velX = velY = 0.f;
				if (since > ceiling)
					sampleCount = sampleNext = 0; // really resting: a stale speed must not come back
			}
		}
		return smoothing ? Move{ velX * tick, velY * tick } : Move{};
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

	// rest gate
	bool gateOpen = false;
	bool gateClockRunning = false;
	Clock::time_point gateTick{};
	float holdX = 0.f, holdY = 0.f; // movement held back while the finger rests
	float leakX = 0.f, leakY = 0.f; // recent net movement, fading over REST_MEMORY

	// smoothing and speed
	bool tracking = false;
	Clock::time_point lastReport{};
	Clock::time_point lastTick{};
	float velX = 0.f, velY = 0.f; // finger speed, in movement units per second
	float intervalEma = 0.f;      // usual time between steps, in seconds
	float bridgeCeiling = 0.025f; // Options::bridgeLimit as last given
	float samplesX[SPEED_SAMPLES] = {};
	float samplesY[SPEED_SAMPLES] = {};
	int sampleCount = 0;
	int sampleNext = 0;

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
};
