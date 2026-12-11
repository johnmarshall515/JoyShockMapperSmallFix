#pragma once
#include <algorithm>
#include <chrono>
#include <cmath>

// Per-controller helper for TouchpadMode::MOUSE.
//
// One finger: JSM is polled faster than the touchpad reports, so most ticks see no new touch data and a plain
// "movement since last tick" delivers the cursor in bursts (move, 0, 0, 0, move, ...). oneFinger() fills the gaps by
// continuing at the finger's recent speed, and takes that predicted movement back out of the next real movement.
// The cursor therefore never lags the finger more than the plain method would, but it moves evenly. The only cost is
// that when the finger stops, the cursor can have run ahead by at most one touchpad step.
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

	// dx and dy are the finger's movement since the previous tick (0 when no new data arrived).
	// Returns the movement to apply this tick.
	Move oneFinger(float dx, float dy, Clock::time_point now, bool smoothing)
	{
		stopScroll();
		if (!smoothing)
		{
			stopCursor();
			return { dx, dy };
		}

		const float tick = tracking ? seconds(now - lastTick) : 0.f;
		lastTick = now;
		if (!tracking)
		{
			tracking = true;
			lastChange = now;
			return { dx, dy }; // first sample: nothing to predict from yet
		}

		if (dx != 0.f || dy != 0.f)
		{
			// New touchpad data. Give the real movement, minus whatever was already predicted for it.
			const float gap = seconds(now - lastChange);
			lastChange = now;
			const Move out{ dx - predX, dy - predY };
			predX = predY = 0.f;
			if (gap <= 0.f || gap > MAX_GAP)
			{
				// A pause, or the first movement after one: no usable speed.
				interval = 0.f;
				velX = velY = 0.f;
				lastDx = lastDy = 0.f;
				return out;
			}
			const float sx = dx / gap;
			const float sy = dy / gap;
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
			lastDx = dx;
			lastDy = dy;
			return out;
		}

		// No new data this tick. Keep moving at the recent speed, but only for about one more touchpad step.
		if (interval > 0.f && seconds(now - lastChange) <= interval * PREDICT_WINDOW)
		{
			const float ex = limited(predX, velX * tick, lastDx);
			const float ey = limited(predY, velY * tick, lastDy);
			predX += ex;
			predY += ey;
			return { ex, ey };
		}
		// The window passed without new data (the finger stopped): forget the prediction instead of correcting
		// it later, so a stop is not followed by a surprise jump back when the finger moves again.
		predX = predY = 0.f;
		return {};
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

private:
	// Seconds without new data after which the finger counts as paused.
	static constexpr float MAX_GAP = 0.08f;
	// How strongly each new speed measurement replaces the running one.
	static constexpr float VELOCITY_BLEND = 0.5f;
	static constexpr float INTERVAL_BLEND = 0.25f;
	// How long past the usual step interval movement is still predicted.
	static constexpr float PREDICT_WINDOW = 1.25f;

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
		return std::clamp(predicted + step, lo, hi) - predicted;
	}

	bool tracking = false;
	Clock::time_point lastChange{};
	Clock::time_point lastTick{};
	float velX = 0.f, velY = 0.f;   // finger speed, in movement units per second
	float lastDx = 0.f, lastDy = 0.f; // the last real step
	float predX = 0.f, predY = 0.f;   // movement already given since the last real step
	float interval = 0.f;           // usual time between steps, in seconds
	float scrollCarry = 0.f;
};
