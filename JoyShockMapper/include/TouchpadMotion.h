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
//   2. Smoothing: JSM is polled faster than the touchpad reports, so most ticks see no new touch data and a plain
//      "movement since last tick" delivers the cursor in bursts. Between reports the cursor keeps moving at the
//      finger's recent speed, and the next real movement has that already-given amount taken out. The cursor never
//      lags the plain method, and it never moves backwards to correct itself. The only cost is that when the finger
//      stops, the cursor can have run ahead by at most one touchpad step.
//   3. Trackpad response (optional): a speed-dependent gain ported from libinput's touchpad acceleration curve (the
//      same one PadForge's "Trackpad" mode uses). Slow movement is scaled down for fine control and fast flicks are
//      scaled up, so a flick can cross the screen.
//
// Two fingers: twoFingers() turns the average vertical movement of both fingers into scroll notches, carrying the
// fractional part over to the next tick, so slow movement still scrolls.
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
		float restRadius = 0.f;         // touchpad units; 0 turns the rest gate off
		bool trackpad = false;          // libinput-style speed-dependent gain
		float trackpadThreshold = 130.f; // mm per second where the gain starts to rise
		float padWidthUnits = 1920.f;   // the touchpad's width in the same units as the movement
		float padWidthMm = 69.f;        // and in millimetres
	};

	// dx and dy are the finger's movement since the previous tick (0 when no new data arrived).
	// Returns the movement to apply this tick.
	Move oneFinger(float dx, float dy, Clock::time_point now, const Options &options)
	{
		stopScroll();
		const Move step = restGate(dx, dy, now, options.restRadius);
		Move out = advance(step, now, options.smoothing);
		if (options.trackpad && interval > 0.f && (out.x != 0.f || out.y != 0.f)) // no gain until a speed is known
		{
			const float gain = trackpadGain(std::hypot(velX, velY), options);
			out.x *= gain;
			out.y *= gain;
		}
		return out;
	}

	// Two-finger scroll. dy is the average vertical movement of the two fingers since the last tick, in the same
	// units as padHeight. Returns whole scroll notches to send this tick; positive means the fingers moved down
	// (with a positive notchesPerHeight). A negative notchesPerHeight reverses the direction.
	int twoFingers(float dy, float padHeight, float notchesPerHeight)
	{
		stopCursor();
		if (padHeight <= 0.f)
			return 0;
		scrollCarry += dy / padHeight * notchesPerHeight;
		const int whole = static_cast<int>(std::trunc(scrollCarry));
		scrollCarry -= static_cast<float>(whole);
		return whole;
	}

	void stopCursor()
	{
		tracking = false;
		predX = predY = velX = velY = lastDx = lastDy = interval = 0.f;
		gateOpen = false;
		holdX = holdY = leakX = leakY = 0.f;
		gateClockRunning = false;
	}

	void stopScroll()
	{
		scrollCarry = 0.f;
	}

	void lift()
	{
		stopCursor();
		stopScroll();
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
	// How strongly each new speed measurement replaces the running one.
	static constexpr float VELOCITY_BLEND = 0.35f;
	static constexpr float INTERVAL_BLEND = 0.2f;
	// How long past the usual step interval movement is still predicted.
	static constexpr float PREDICT_WINDOW = 1.25f;
	// Rest gate: how quickly net movement is forgotten, and the fraction of the radius below which the finger counts
	// as resting again.
	static constexpr float REST_MEMORY = 0.12f;
	static constexpr float REST_RELEASE = 0.5f;

	static float seconds(Clock::duration d)
	{
		return std::chrono::duration<float>(d).count();
	}

	// How much of step may be added to what is already predicted, without passing limit (the last real step) or
	// reversing direction.
	static float limited(float predicted, float step, float limit)
	{
		const float lo = std::min(0.f, limit);
		const float hi = std::max(0.f, limit);
		const float allowed = std::clamp(predicted + step, lo, hi) - predicted;
		// Already past the limit (the finger slowed down): predict nothing more, never pull the cursor back.
		return (allowed > 0.f) == (step > 0.f) ? allowed : 0.f;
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
		predX = predY = velX = velY = lastDx = lastDy = interval = 0.f;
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
			if (gap <= 0.f || gap > MAX_GAP)
			{
				// A pause, or the first movement after one: no usable speed.
				interval = 0.f;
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
			}
			else
			{
				velX = sx;
				velY = sy;
				interval = gap;
			}
			lastDx = step.x;
			lastDy = step.y;
			return out;
		}

		// No new data this tick.
		if (smoothing && interval > 0.f && seconds(now - lastChange) <= interval * PREDICT_WINDOW)
		{
			const float ex = limited(predX, velX * tick, lastDx);
			const float ey = limited(predY, velY * tick, lastDy);
			predX += ex;
			predY += ey;
			return { ex, ey };
		}
		// Past the prediction window: stop predicting, but keep what was already given on record, because a late
		// report still contains that movement and must have it taken out. Only after a real pause (the finger has
		// stopped) is it forgotten, so a stop is not followed by a surprise correction when the finger moves again.
		if (seconds(now - lastChange) > MAX_GAP)
		{
			velX = velY = 0.f;
			predX = predY = 0.f;
		}
		return {};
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

	float scrollCarry = 0.f;
};
