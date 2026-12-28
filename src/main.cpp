/*
 * Smart Desk | ESP32 Arduino / PlatformIO
 * v2.2: measured factory speed defaults; no armed timeout; refresh time after flash writes; directional runtime positioning; sonar is advisory during travel.
 * Original wiring and config NVS format unchanged.
 * Serial monitor: 115200 baud, newline ending.
 */
#include <Arduino.h>
#include <Preferences.h>
#include <driver/gpio.h>
#include <math.h>
#include <ctype.h>
#include <string.h>

// -------------------- Hardware --------------------
constexpr int PIN_SET = 18, PIN_UP = 19, PIN_DOWN = 21, PIN_MODE = 22;
constexpr int BUZZER_POS = 17, BUZZER_NEG = 16;
constexpr int RELAY_UP = 32, RELAY_DOWN = 33; // confirmed directions
constexpr int SONAR_ECHO = 26, SONAR_TRIG = 27;

// -------------------- Configuration --------------------
constexpr uint32_t SIT_MS = 40UL * 60 * 1000;
constexpr uint32_t STAND_MS = 20UL * 60 * 1000;
constexpr uint32_t HOLD_MS = 2000, DEBOUNCE_MS = 30, RELAY_GAP_MS = 80;
constexpr uint32_t MAX_TARGET_RUN_MS = 45000;
constexpr uint32_t MAX_SPEED_RUN_MS = 45000; // Actual motor-on duration, not waiting for input.
constexpr uint32_t SONAR_PERIOD_MS = 70, SONAR_STALE_MS = 350;
constexpr uint32_t SETTLE_MS = 450, WARNING_PAUSE_MS = 3000;
constexpr float SLOT_CM = 1.0f, LIMIT_MARGIN_CM = 3.0f;
constexpr float MIN_PRESET_SEPARATION_CM = 5.0f;
constexpr float SENSOR_MIN_CM = 2.0f, SENSOR_MAX_CM = 400.0f;
constexpr float MAX_EXPECTED_SPEED_CM_S = 8.0f;
constexpr uint32_t CONFIG_MAGIC = 0x53444553; // SDES
constexpr uint16_t CONFIG_VERSION = 1;
constexpr uint8_t HAVE_MIN = 1, HAVE_MAX = 2, HAVE_PRESETS = 4;
static bool elapsed(uint32_t now, uint32_t since, uint32_t interval)
{
	return uint32_t(now - since) >= interval;
}
static bool inRange(float v, float lo, float hi)
{
	return isfinite(v) && v >= lo && v <= hi;
}

// -------------------- Persistent configuration --------------------
struct DeskConfig
{
	uint32_t magic;
	uint16_t version;
	uint8_t flags;
	uint8_t reserved;
	float minHeight, maxHeight, sittingHeight, standingHeight;
};
Preferences prefs;
bool storageReady = false;
DeskConfig config{};
DeskConfig emptyConfig()
{
	DeskConfig c{};
	c.magic = CONFIG_MAGIC;
	c.version = CONFIG_VERSION;
	return c;
}
bool limitsValid(const DeskConfig &c)
{
	return (c.flags & (HAVE_MIN | HAVE_MAX)) == (HAVE_MIN | HAVE_MAX) &&
		   inRange(c.minHeight, SENSOR_MIN_CM, SENSOR_MAX_CM) &&
		   inRange(c.maxHeight, SENSOR_MIN_CM, SENSOR_MAX_CM) &&
		   c.maxHeight - c.minHeight >= MIN_PRESET_SEPARATION_CM;
}
bool presetsValid(const DeskConfig &c)
{
	return limitsValid(c) && (c.flags & HAVE_PRESETS) &&
		   inRange(c.sittingHeight, c.minHeight, c.maxHeight) &&
		   inRange(c.standingHeight, c.minHeight, c.maxHeight) &&
		   c.standingHeight - c.sittingHeight >= MIN_PRESET_SEPARATION_CM;
}
void loadConfig()
{
	config = emptyConfig();
	storageReady = prefs.begin("smartdesk", false);
	if (!storageReady)
	{
		Serial.println("[NVS] Open failed");
		return;
	}
	DeskConfig c{};
	if (prefs.getBytesLength("config") != sizeof(c) ||
		prefs.getBytes("config", &c, sizeof(c)) != sizeof(c) ||
		c.magic != CONFIG_MAGIC || c.version != CONFIG_VERSION)
	{
		Serial.println("[NVS] No compatible saved calibration");
		return;
	}
	c.flags &= HAVE_MIN | HAVE_MAX | HAVE_PRESETS;
	if (!inRange(c.minHeight, SENSOR_MIN_CM, SENSOR_MAX_CM))
		c.flags &= ~HAVE_MIN;
	if (!inRange(c.maxHeight, SENSOR_MIN_CM, SENSOR_MAX_CM))
		c.flags &= ~HAVE_MAX;
	if ((c.flags & 3) == 3 && !limitsValid(c))
		c.flags = 0;
	if (!presetsValid(c))
		c.flags &= ~HAVE_PRESETS;
	config = c;
}
bool saveConfig(const DeskConfig &candidate)
{
	if (!storageReady || prefs.putBytes("config", &candidate, sizeof(candidate)) != sizeof(candidate))
	{
		Serial.println("[NVS] Save failed; prior RAM configuration retained");
		return false;
	}
	config = candidate;
	return true;
}

// -------------------- Independent runtime calibration --------------------
constexpr uint32_t SPEED_MAGIC = 0x53504432, POSE_MAGIC = 0x504F5332;
constexpr float MAX_UNCERTAINTY_CM = 5.0f, CORRECTION_CM = 2.0f;
// Measured on this desk: separate speed and motor startup delays.
constexpr float DEFAULT_UP_CM_S = 3.778f, DEFAULT_DOWN_CM_S = 4.807f;
constexpr float DEFAULT_UP_DELAY_S = 0.589f, DEFAULT_DOWN_DELAY_S = 0.040f;
struct SpeedConfig
{
	uint32_t magic;
	float minHeight, maxHeight, up, down, upDelay, downDelay;
};
struct PoseRecord
{
	uint32_t magic;
	float minHeight, maxHeight, height, uncertainty;
	uint32_t clean;
};
static_assert(sizeof(DeskConfig) == 24, "Keep original NVS layout");
SpeedConfig speeds{};
SpeedConfig defaultSpeeds()
{
	return SpeedConfig{SPEED_MAGIC, config.minHeight, config.maxHeight,
					   DEFAULT_UP_CM_S, DEFAULT_DOWN_CM_S, DEFAULT_UP_DELAY_S, DEFAULT_DOWN_DELAY_S};
}
float estimated = NAN, uncertainty = INFINITY;
bool poseDirty = false, poseNeedsSave = false, correctionPending = false;
float bounded(float x, float lo, float hi) { return fmaxf(lo, fminf(hi, x)); }
bool sameLimits(float lo, float hi)
{
	return limitsValid(config) && fabsf(lo - config.minHeight) < 0.001f &&
		   fabsf(hi - config.maxHeight) < 0.001f;
}
bool speedValid(float v, float lag)
{
	return inRange(v, 0.2f, MAX_EXPECTED_SPEED_CM_S) && inRange(lag, -0.3f, 2.0f);
}
bool speedsReady()
{
	return speeds.magic == SPEED_MAGIC && sameLimits(speeds.minHeight, speeds.maxHeight) &&
		   speedValid(speeds.up, speeds.upDelay) && speedValid(speeds.down, speeds.downDelay);
}
bool poseKnown()
{
	return limitsValid(config) && inRange(estimated, config.minHeight, config.maxHeight) &&
		   inRange(uncertainty, 0, 1000);
}
bool positioningReady() { return speedsReady() && poseKnown() && uncertainty <= MAX_UNCERTAINTY_CM; }
bool writePose(bool clean)
{
	PoseRecord p{POSE_MAGIC, config.minHeight, config.maxHeight, estimated, uncertainty,
				 uint32_t(clean && poseKnown())};
	if (!storageReady || prefs.putBytes("pose_v2", &p, sizeof(p)) != sizeof(p))
		return false;
	poseDirty = !p.clean;
	poseNeedsSave = false;
	return true;
}
void anchorPose(float h)
{
	estimated = bounded(h, config.minHeight, config.maxHeight);
	uncertainty = 0.5f;
	poseNeedsSave = true;
	correctionPending = false;
}
void loadRuntime()
{
	speeds = defaultSpeeds();
	SpeedConfig sc{};
	if (storageReady && prefs.getBytesLength("speed_v2") == sizeof(sc) &&
		prefs.getBytes("speed_v2", &sc, sizeof(sc)) == sizeof(sc) &&
		sc.magic == SPEED_MAGIC && sameLimits(sc.minHeight, sc.maxHeight))
	{
		if (speedValid(sc.up, sc.upDelay))
		{
			speeds.up = sc.up;
			speeds.upDelay = sc.upDelay;
		}
		if (speedValid(sc.down, sc.downDelay))
		{
			speeds.down = sc.down;
			speeds.downDelay = sc.downDelay;
		}
	}
	PoseRecord p{};
	if (storageReady && prefs.getBytesLength("pose_v2") == sizeof(p) &&
		prefs.getBytes("pose_v2", &p, sizeof(p)) == sizeof(p) &&
		p.magic == POSE_MAGIC && sameLimits(p.minHeight, p.maxHeight) &&
		p.clean == 1 && inRange(p.height, config.minHeight, config.maxHeight) &&
		inRange(p.uncertainty, 0, 1000))
	{
		estimated = p.height;
		uncertainty = p.uncertainty;
	}
	// Otherwise require an explicit clear-sonar sync or endpoint speed calibration.
}
void invalidateRuntime()
{
	speeds = SpeedConfig{};
	estimated = NAN;
	uncertainty = INFINITY;
	poseNeedsSave = true;
	// A different range invalidates old records by range matching as well.
	if (storageReady)
	{
		if (prefs.putBytes("speed_v2", &speeds, sizeof(speeds)) != sizeof(speeds))
			Serial.println("[NVS] Speed invalidation failed");
		if (!writePose(false))
			Serial.println("[NVS] Pose invalidation failed");
	}
	speeds = defaultSpeeds();
}

// -------------------- Buttons --------------------
struct Button
{
	int pin;
	bool raw = false, stable = false, pressed = false, released = false;
	uint32_t changed = 0, heldSince = 0;
	explicit Button(int p) : pin(p) {}
	void begin()
	{
		pinMode(pin, INPUT_PULLUP);
		raw = stable = digitalRead(pin) == LOW;
		changed = heldSince = millis();
	}
	void poll(uint32_t now)
	{
		pressed = released = false;
		bool v = digitalRead(pin) == LOW;
		if (v != raw)
		{
			raw = v;
			changed = now;
		}
		if (raw != stable && elapsed(now, changed, DEBOUNCE_MS))
		{
			stable = raw;
			pressed = stable;
			released = !stable;
			if (pressed)
				heldSince = now;
		}
	}
};
Button setBtn(PIN_SET), upBtn(PIN_UP), downBtn(PIN_DOWN), modeBtn(PIN_MODE);
bool allReleased()
{
	return !setBtn.raw && !upBtn.raw && !downBtn.raw &&
		   !setBtn.stable && !upBtn.stable && !downBtn.stable;
}
bool anyRawButton() { return setBtn.raw || upBtn.raw || downBtn.raw; }

// -------------------- Relay and buzzer --------------------
void outputInit(int pin, bool level)
{
	gpio_num_t g = static_cast<gpio_num_t>(pin);
	gpio_set_level(g, level);
	gpio_set_direction(g, GPIO_MODE_OUTPUT);
}
void outputWrite(int pin, bool level)
{
	gpio_set_level(static_cast<gpio_num_t>(pin), level);
}
enum class Direction : int8_t
{
	Down = -1,
	Stop = 0,
	Up = 1
};
Direction motor = Direction::Stop;
uint32_t motorOffAt = 0, motorOnAt = 0, trackedAt = 0;
bool motorStorageFault = false;
void trackMotor(uint32_t now)
{
	if (motor == Direction::Stop)
		return;
	uint32_t prev = trackedAt - motorOnAt;
	uint32_t curr = now - motorOnAt;
	trackedAt = now;
	bool up = motor == Direction::Up;
	float v = up ? speeds.up : speeds.down, lag = up ? speeds.upDelay : speeds.downDelay;
	if (!poseKnown() || !sameLimits(speeds.minHeight, speeds.maxHeight) || !speedValid(v, lag))
	{
		estimated = NAN;
		uncertainty = INFINITY;
		return;
	}
	// Negative fitted intercept delays are treated as zero, conservatively.
	float delayMs = fmaxf(0, lag * 1000);
	float dt = fmaxf(0, float(curr) - delayMs) - fmaxf(0, float(prev) - delayMs);
	float distance = dt * 0.001f * v;
	estimated = bounded(estimated + (up ? distance : -distance), config.minHeight, config.maxHeight);
	uncertainty += distance * 0.03f;
}
void stopMotor(uint32_t now)
{
	outputWrite(RELAY_UP, HIGH);
	outputWrite(RELAY_DOWN, HIGH);
	if (motor != Direction::Stop)
	{
		now = millis();
		trackMotor(now);
		motorOffAt = now;
		poseNeedsSave = true;
		correctionPending = true;
	}
	motor = Direction::Stop;
}
void drive(Direction requested, uint32_t now)
{
	if (requested == Direction::Stop)
	{
		stopMotor(now);
		return;
	}
	if (motor == requested)
		return;
	if (motor != Direction::Stop)
	{
		stopMotor(now);
		return; // Never reverse within the same call.
	}
	now = millis(); // stopMotor and NVS can advance the clock.
	if (!elapsed(now, motorOffAt, RELAY_GAP_MS))
		return;
	outputWrite(RELAY_UP, HIGH);
	outputWrite(RELAY_DOWN, HIGH);
	if (!poseDirty && !writePose(false))
	{
		if (!motorStorageFault)
			Serial.println("[NVS] Cannot mark movement dirty; motion inhibited");
		motorStorageFault = true;
		return;
	}
	motorStorageFault = false;
	motorOnAt = trackedAt = millis();
	if (poseKnown())
		uncertainty += 0.12f;
	outputWrite(requested == Direction::Up ? RELAY_UP : RELAY_DOWN, LOW);
	motor = requested;
}
struct Buzzer
{
	uint8_t remaining = 0;
	bool on = false;
	uint32_t changed = 0, duration = 85, gap = 100;
	void clear()
	{
		outputWrite(BUZZER_POS, LOW);
		on = false;
		remaining = 0;
	}
	void play(uint8_t count, uint32_t now, uint32_t pulse = 85, uint32_t spacing = 100)
	{
		clear();
		if (!count)
			return;
		remaining = count;
		changed = now;
		duration = pulse;
		gap = spacing;
		on = true;
		outputWrite(BUZZER_POS, HIGH);
	}
	void poll(uint32_t now)
	{
		if (!remaining)
			return;
		if (on && elapsed(now, changed, duration))
		{
			outputWrite(BUZZER_POS, LOW);
			on = false;
			--remaining;
			changed = now;
		}
		else if (!on && elapsed(now, changed, gap))
		{
			outputWrite(BUZZER_POS, HIGH);
			on = true;
			changed = now;
		}
	}
	bool busy() const { return remaining != 0; }
} buzzer;

// -------------------- Interrupt-driven sonar --------------------
portMUX_TYPE echoMux = portMUX_INITIALIZER_UNLOCKED;
volatile bool echoArmed = false, echoRising = false, echoDone = false;
volatile uint32_t echoRiseUs = 0, echoWidthUs = 0;
void IRAM_ATTR echoISR()
{
	uint32_t t = micros();
	bool high = gpio_get_level(static_cast<gpio_num_t>(SONAR_ECHO));
	portENTER_CRITICAL_ISR(&echoMux);
	if (echoArmed)
	{
		if (high)
		{
			echoRiseUs = t;
			echoRising = true;
		}
		else if (echoRising)
		{
			echoWidthUs = t - echoRiseUs;
			echoDone = true;
			echoArmed = false;
			echoRising = false;
		}
	}
	portEXIT_CRITICAL_ISR(&echoMux);
}
struct Sonar
{
	static constexpr uint8_t N = 5;
	float samples[N]{};
	uint8_t count = 0, head = 0;
	float height = NAN, lastRaw = NAN, spread = INFINITY;
	uint32_t lastAccepted = 0, lastPing = 0, pingUs = 0, sequence = 0;
	bool pending = false;
	void begin()
	{
		pinMode(SONAR_ECHO, INPUT);
		pinMode(SONAR_TRIG, OUTPUT);
		digitalWrite(SONAR_TRIG, LOW);
		attachInterrupt(digitalPinToInterrupt(SONAR_ECHO), echoISR, CHANGE);
	}
	bool fresh(uint32_t now) const
	{
		return count == N && isfinite(height) && !elapsed(now, lastAccepted, SONAR_STALE_MS);
	}
	bool stable(uint32_t now) const
	{
		return fresh(now) && elapsed(now, lastMotionAt, 500) && spread <= 1.0f;
	}
	uint32_t lastMotionAt = 0;
	void clearWindow()
	{
		count = head = 0;
		lastRaw = height = NAN;
		spread = INFINITY;
	}
	void accept(float raw, uint32_t now, bool targeting, bool commissioning)
	{
		(void)targeting;
		if (!inRange(raw, SENSOR_MIN_CM, SENSOR_MAX_CM))
			return;
		if (!commissioning && limitsValid(config) &&
			!inRange(raw, config.minHeight - LIMIT_MARGIN_CM, config.maxHeight + LIMIT_MARGIN_CM))
			return;
		// Reacquisition is allowed even during travel; readings cannot command motion.
		if (count && elapsed(now, lastAccepted, SONAR_STALE_MS))
		{
			clearWindow();
		}
		if (isfinite(lastRaw))
		{
			float dt = uint32_t(now - lastAccepted) * 0.001f;
			float allowed = 1.5f + MAX_EXPECTED_SPEED_CM_S * dt;
			if (fabsf(raw - lastRaw) > allowed)
				return;
		}
		lastRaw = raw;
		lastAccepted = now;
		samples[head] = raw;
		head = (head + 1) % N;
		if (count < N)
			++count;
		float sorted[N];
		for (uint8_t i = 0; i < count; ++i)
			sorted[i] = samples[i];
		for (uint8_t i = 1; i < count; ++i)
		{
			float x = sorted[i];
			int j = i - 1;
			while (j >= 0 && sorted[j] > x)
			{
				sorted[j + 1] = sorted[j];
				--j;
			}
			sorted[j + 1] = x;
		}
		spread = sorted[count - 1] - sorted[0];
		height = sorted[count / 2];
		++sequence;
	}
	void poll(uint32_t now, bool targeting, bool commissioning)
	{
		if (motor != Direction::Stop)
			lastMotionAt = now;
		if (pending)
		{
			bool done;
			uint32_t width;
			portENTER_CRITICAL(&echoMux);
			done = echoDone;
			width = echoWidthUs;
			if (done)
				echoDone = false;
			if (!done && uint32_t(micros() - pingUs) >= 26000)
			{
				echoArmed = false;
				echoRising = false;
				pending = false;
			}
			portEXIT_CRITICAL(&echoMux);
			if (done)
			{
				pending = false;
				accept(width * 0.01715f, now, targeting, commissioning);
			}
		}
		if (!pending && elapsed(now, lastPing, SONAR_PERIOD_MS))
		{
			lastPing = now;
			// A stuck-HIGH line is invalid, not a range measurement.
			if (digitalRead(SONAR_ECHO) == HIGH)
				return;
			portENTER_CRITICAL(&echoMux);
			echoArmed = true;
			echoRising = false;
			echoDone = false;
			portEXIT_CRITICAL(&echoMux);
			pending = true;
			pingUs = micros();
			digitalWrite(SONAR_TRIG, HIGH);
			delayMicroseconds(10);
			digitalWrite(SONAR_TRIG, LOW);
		}
	}
} sonar;

// -------------------- Speed commissioning --------------------
enum class SpeedStage
{
	Idle,
	Armed,
	Running,
	Settling
};
struct SpeedRun
{
	SpeedStage stage = SpeedStage::Idle;
	Direction direction = Direction::Stop;
	uint32_t started = 0, stopped = 0, seq = 0;
	unsigned n = 0;
	double sx = 0, sy = 0, sxx = 0, sxy = 0, syy = 0;
	float low = INFINITY, high = -INFINITY;
	void cancel() { *this = SpeedRun{}; }
	void sample(float x, float y)
	{
		++n;
		sx += x;
		sy += y;
		sxx += double(x) * x;
		sxy += double(x) * y;
		syy += double(y) * y;
		low = fminf(low, y);
		high = fmaxf(high, y);
	}
	bool fit(float &v, float &lag) const
	{
		if (n < 12 || high - low < 0.45f * (config.maxHeight - config.minHeight))
			return false;
		double xx = sxx - sx * sx / n, xy = sxy - sx * sy / n, yy = syy - sy * sy / n;
		if (xx <= 0)
			return false;
		double slope = xy / xx;
		v = float(slope);
		if (!(v > 0))
			return false;
		lag = float(-(sy - slope * sx) / n / slope);
		double rms = sqrt(fmax(0.0, (yy - slope * xy) / n));
		return rms <= 0.8 && speedValid(v, lag);
	}
} speedRun;

// -------------------- Application state --------------------
enum class Calibration
{
	None,
	Sit,
	Stand
};
enum class Travel
{
	Idle,
	Warning,
	Moving,
	Settling
};
enum class Phase
{
	Sit,
	Stand
};
Calibration calibration = Calibration::None;
Travel travel = Travel::Idle;
Phase phase = Phase::Sit;
bool autoSelected = false, cycleActive = false, blockButtons = true;
bool setTracking = false, longHandled = false;
bool scheduledTravel = false, targetStand = false;
bool commissioning = false;
float temporarySit = NAN, target = NAN, startHeight = NAN;
Direction targetDirection = Direction::Stop;
uint32_t phaseStart = 0, travelStart = 0, settleAt = 0, motionBudget = 0;
uint32_t warningQuietAt = 0;
bool warningQuiet = false;

void restartCycle(uint32_t now)
{
	phase = Phase::Sit;
	phaseStart = now;
	cycleActive = autoSelected && calibration == Calibration::None &&
				  presetsValid(config) && positioningReady() && !commissioning &&
				  speedRun.stage == SpeedStage::Idle;
}
void clearTravel(uint32_t now)
{
	stopMotor(now);
	travel = Travel::Idle;
	target = NAN;
	targetDirection = Direction::Stop;
}
void cancelTravel(uint32_t now, const char *reason, bool fault)
{
	clearTravel(now);
	blockButtons = true;
	setTracking = false;
	longHandled = false;
	restartCycle(now);
	if (fault)
		cycleActive = false;
	buzzer.play(fault ? 3 : 1, now, fault ? 230 : 85);
	Serial.printf("[TRAVEL] %s: %s\n", fault ? "FAULT" : "CANCELLED", reason);
}
void finishTravel(uint32_t now)
{
	bool scheduled = scheduledTravel, standing = targetStand;
	bool agrees = sonar.stable(now) && fabsf(sonar.height - target) <= CORRECTION_CM;
	Serial.printf("[TRAVEL] Estimated target %.2f cm reached; sonar %s\n",
				  target, agrees ? "agrees" : "unverified (no retry)");
	clearTravel(now);
	if (scheduled && autoSelected)
	{
		phase = standing ? Phase::Stand : Phase::Sit;
		phaseStart = now;
	}
	buzzer.play(2, now);
}
bool startTravel(bool standing, bool scheduled, uint32_t now)
{
	if (!presetsValid(config) || commissioning || !positioningReady() ||
		speedRun.stage != SpeedStage::Idle)
	{
		Serial.println("[TRAVEL] Requires presets, calibrated speeds and a trusted estimate; see status/sync");
		buzzer.play(3, now, 230);
		if (scheduled)
			cycleActive = false;
		return false;
	}
	motorStorageFault = false;
	targetStand = standing;
	scheduledTravel = scheduled;
	target = standing ? config.standingHeight : config.sittingHeight;
	if (fabsf(target - estimated) <= SLOT_CM)
	{
		finishTravel(now);
		return true;
	}
	travel = Travel::Warning;
	warningQuiet = !scheduled;
	warningQuietAt = now;
	buzzer.play(scheduled ? 2 : 1, now, scheduled ? 150 : 85, 150);
	if (scheduled)
		Serial.println("[AUTO] Movement in 3 seconds after warning");
	return true;
}
void updateTravel(uint32_t now)
{
	if (travel == Travel::Idle)
		return;
	if (anyRawButton() || modeBtn.raw != autoSelected)
	{
		cancelTravel(now, "User brake", false);
		return;
	}
	if (travel == Travel::Warning)
	{
		if (buzzer.busy())
			return;
		if (scheduledTravel)
		{
			if (!warningQuiet)
			{
				warningQuiet = true;
				warningQuietAt = now;
			}
			if (!elapsed(now, warningQuietAt, WARNING_PAUSE_MS))
				return;
		}
		if (!positioningReady())
		{
			cancelTravel(now, "Position uncertainty", true);
			return;
		}
		startHeight = estimated;
		if (fabsf(target - startHeight) <= SLOT_CM)
		{
			finishTravel(now);
			return;
		}
		targetDirection = target > startHeight ? Direction::Up : Direction::Down;
		bool up = targetDirection == Direction::Up;
		float v = up ? speeds.up : speeds.down, lag = up ? speeds.upDelay : speeds.downDelay;
		float expected = 1000 * (fabsf(target - startHeight) / v + fmaxf(0, lag));
		if (expected + 1000 > MAX_TARGET_RUN_MS)
		{
			cancelTravel(now, "Target exceeds runtime limit", true);
			return;
		}
		motionBudget = uint32_t(expected + 1000);
		travelStart = now;
		travel = Travel::Moving;
		Serial.printf("[TRAVEL] Estimate %.2f -> %.2f cm (%.2f cm/s)\n", startHeight, target, v);
	}
	if (travel == Travel::Moving)
	{
		if (!poseKnown() || elapsed(now, travelStart, motionBudget) || motorStorageFault)
		{
			cancelTravel(now, "Runtime/position fault", true);
			return;
		}
		bool crossed = targetDirection == Direction::Up ? estimated >= target : estimated <= target;
		if (crossed)
		{
			stopMotor(now);
			travel = Travel::Settling;
			settleAt = now;
			return;
		}
		drive(targetDirection, now);
		if (motorStorageFault)
			cancelTravel(now, "NVS movement marker failed", true);
	}
	if (travel == Travel::Settling && elapsed(now, settleAt, SETTLE_MS + 150))
		finishTravel(now);
}

bool beginSpeed(bool up, uint32_t now)
{
	float endpoint = up ? config.minHeight : config.maxHeight;
	if (!limitsValid(config) || commissioning || !sonar.stable(now) ||
		fabsf(sonar.height - endpoint) > 2.0f)
	{
		Serial.println("[SPEED] Clear sonar; start at the opposite physical endpoint, release buttons and wait");
		return false;
	}
	speedRun.cancel();
	speedRun.stage = SpeedStage::Armed;
	speedRun.direction = up ? Direction::Up : Direction::Down;
	speedRun.started = 0; // Armed indefinitely, until actual directional movement.
	Serial.printf("[SPEED] Armed: hold %s until physical endpoint, then release (no waiting timeout)\n", up ? "UP" : "DOWN");
	return true;
}
void updateSpeed(uint32_t now)
{
	now = millis(); // motorOnAt may be newer than the loop timestamp after NVS commit.
	if (speedRun.stage == SpeedStage::Idle)
		return;
	if (autoSelected || modeBtn.raw || setBtn.raw ||
		(motor != Direction::Stop && motor != speedRun.direction))
	{
		speedRun.cancel();
		stopMotor(now);
		blockButtons = true;
		Serial.println("[SPEED] Cancelled");
		return;
	}
	if (speedRun.stage == SpeedStage::Armed)
	{
		if (motor != speedRun.direction)
			return;
		const Button &held = speedRun.direction == Direction::Up ? upBtn : downBtn;
		if (!held.raw || !held.stable)
		{
			stopMotor(now);
			speedRun.cancel();
			blockButtons = true;
			Serial.println("[SPEED] Cancelled: no valid held direction button");
			return;
		}
		speedRun.stage = SpeedStage::Running;
		speedRun.started = motorOnAt;
		speedRun.seq = sonar.sequence;
		Serial.println("[SPEED] Motor started; measuring");
	}
	bool up = speedRun.direction == Direction::Up;
	if (speedRun.stage == SpeedStage::Running)
	{
		if (motor == Direction::Stop)
		{
			speedRun.stage = SpeedStage::Settling;
			speedRun.stopped = now;
		}
		else if (elapsed(now, speedRun.started, MAX_SPEED_RUN_MS))
		{
			stopMotor(now);
			blockButtons = true;
			speedRun.cancel();
			Serial.println("[SPEED] Calibration timeout: motor on for 45 seconds");
			return;
		}
		else if (speedRun.seq != sonar.sequence)
		{
			speedRun.seq = sonar.sequence;
			float span = config.maxHeight - config.minHeight;
			float y = up ? sonar.lastRaw - config.minHeight : config.maxHeight - sonar.lastRaw;
			uint32_t sampleAge = sonar.lastAccepted - speedRun.started;
			if (sampleAge <= MAX_SPEED_RUN_MS && inRange(y, 0.15f * span, 0.85f * span))
				speedRun.sample(float(sampleAge) * 0.001f, y);
		}
	}
	if (speedRun.stage == SpeedStage::Settling)
	{
		if (motor != Direction::Stop || anyRawButton())
		{
			speedRun.cancel();
			stopMotor(now);
			blockButtons = true;
			Serial.println("[SPEED] Interrupted; retry");
			return;
		}
		if (!elapsed(now, speedRun.stopped, 800))
			return;
		if (!sonar.stable(now) && !elapsed(now, speedRun.stopped, 3000))
			return;
		float endpoint = up ? config.maxHeight : config.minHeight, v = 0, lag = 0;
		bool ok = sonar.stable(now) && fabsf(sonar.height - endpoint) <= 2 &&
				  speedRun.fit(v, lag);
		if (ok)
		{
			SpeedConfig candidate = speeds;
			if (!sameLimits(candidate.minHeight, candidate.maxHeight))
				candidate = defaultSpeeds();
			candidate.magic = SPEED_MAGIC;
			candidate.minHeight = config.minHeight;
			candidate.maxHeight = config.maxHeight;
			if (up)
			{
				candidate.up = v;
				candidate.upDelay = lag;
			}
			else
			{
				candidate.down = v;
				candidate.downDelay = lag;
			}
			ok = storageReady && prefs.putBytes("speed_v2", &candidate, sizeof(candidate)) == sizeof(candidate);
			if (ok)
			{
				speeds = candidate;
				anchorPose(sonar.height);
				Serial.printf("[SPEED] %s saved: %.3f cm/s, lag %.3f s\n", up ? "UP" : "DOWN", v, lag);
			}
		}
		if (!ok)
			Serial.println("[SPEED] Rejected: need clear sonar, continuous full travel and stable endpoint; old speeds retained");
		speedRun.cancel();
		buzzer.play(ok ? 2 : 3, now);
	}
}

void passiveTracking(uint32_t now)
{
	// A single observation cannot anchor position. Require a stationary stable
	// window and repeated agreement; never correct while the actuator is moving.
	static uint32_t seq = 0;
	static unsigned agree = 0;
	if (motor != Direction::Stop || speedRun.stage != SpeedStage::Idle ||
		commissioning || calibration != Calibration::None || travel != Travel::Idle ||
		!sonar.stable(now) || !poseKnown() || uncertainty > MAX_UNCERTAINTY_CM)
	{
		agree = 0;
		return;
	}
	if (seq == sonar.sequence)
		return;
	seq = sonar.sequence;
	if (fabsf(sonar.height - estimated) > CORRECTION_CM)
	{
		agree = 0;
		return;
	}
	if (++agree < 8)
		return;
	agree = 0;
	// Correct only once per movement/explicit anchor, not repeatedly at rest:
	// repeated small false echoes must not be able to walk the estimate away.
	if (correctionPending)
	{
		anchorPose(sonar.height);
		if (!writePose(true))
			Serial.println("[NVS] Pose save failed");
	}
}
void persistStoppedPose(uint32_t now)
{
	now = millis();
	if (motor != Direction::Stop || !poseNeedsSave || speedRun.stage != SpeedStage::Idle ||
		!elapsed(now, motorOffAt, 1800))
		return;
	// Persist even when blocked; the estimate remains explicitly unverified.
	if (!writePose(poseKnown()))
	{
		poseNeedsSave = false; // avoid flash retry loop
		Serial.println("[NVS] Pose save failed; sync may be required after reboot");
	}
}

void longSet(uint32_t now)
{
	if (speedRun.stage != SpeedStage::Idle)
	{
		Serial.println("[CAL] Cancel speed calibration first");
		return;
	}
	if (commissioning || !limitsValid(config))
	{
		Serial.println("[CAL] Finish physical min/max commissioning first");
		buzzer.play(3, now, 230);
		return;
	}
	if (calibration == Calibration::None)
	{
		stopMotor(now);
		calibration = Calibration::Sit;
		cycleActive = false;
		temporarySit = NAN;
		buzzer.play(3, now);
		Serial.println("[CAL] Adjust SITTING height, then hold SET");
		return;
	}
	if (!sonar.stable(now) || !inRange(sonar.height, config.minHeight, config.maxHeight))
	{
		buzzer.play(3, now, 230);
		Serial.println("[CAL] Height unstable or outside physical limits; try again");
		return;
	}
	if (calibration == Calibration::Sit)
	{
		temporarySit = sonar.height;
		calibration = Calibration::Stand;
		anchorPose(sonar.height);
		buzzer.play(2, now);
		Serial.printf("[CAL] Sitting %.1f cm. Adjust STANDING height, then hold SET\n", temporarySit);
		return;
	}
	DeskConfig candidate = config;
	candidate.sittingHeight = temporarySit;
	candidate.standingHeight = sonar.height;
	candidate.flags |= HAVE_PRESETS;
	if (!presetsValid(candidate) || !saveConfig(candidate))
	{
		buzzer.play(3, now, 230);
		Serial.println("[CAL] Invalid standing height or save failed; try again");
		return;
	}
	calibration = Calibration::None;
	temporarySit = NAN;
	anchorPose(sonar.height);
	restartCycle(now);
	buzzer.play(2, now);
	Serial.println("[CAL] Both presets saved");
}
void shortSet(uint32_t now)
{
	if (calibration != Calibration::None || commissioning || speedRun.stage != SpeedStage::Idle)
	{
		Serial.println("[SET] Hold SET to capture calibration height");
		return;
	}
	if (!presetsValid(config) || !positioningReady())
	{
		buzzer.play(3, now, 230);
		Serial.println("[SET] Calibrate speeds/presets or sync; see status");
		return;
	}
	float sitError = fabsf(estimated - config.sittingHeight);
	float standError = fabsf(estimated - config.standingHeight);
	bool standing = sitError <= SLOT_CM ||
					(standError > SLOT_CM && standError < sitError);
	startTravel(standing, false, now);
}
void updateManual(uint32_t now)
{
	// Hold-to-run, independent of sonar, preserving original desk limit protection.
	// Raw release stops motor without waiting for input debounce.
	if (upBtn.raw && downBtn.raw)
	{
		blockButtons = true;
		setTracking = false;
		stopMotor(now);
		return;
	}
	if (blockButtons || setBtn.raw || setBtn.stable || speedRun.stage == SpeedStage::Settling)
	{
		stopMotor(now);
		return;
	}
	if (speedRun.stage != SpeedStage::Idle &&
		((upBtn.raw && speedRun.direction != Direction::Up) ||
		 (downBtn.raw && speedRun.direction != Direction::Down)))
	{
		speedRun.cancel();
		stopMotor(now);
		blockButtons = true;
		Serial.println("[SPEED] Wrong direction; cancelled");
		return;
	}
	if (upBtn.raw && upBtn.stable && !downBtn.raw && !downBtn.stable)
		drive(Direction::Up, now);
	else if (downBtn.raw && downBtn.stable && !upBtn.raw && !upBtn.stable)
		drive(Direction::Down, now);
	else
		stopMotor(now);
}
void updateButtons(uint32_t now)
{
	if (modeBtn.pressed || modeBtn.released)
	{
		if (travel != Travel::Idle)
			cancelTravel(now, "Mode changed", false);
		stopMotor(now);
		speedRun.cancel();
		autoSelected = modeBtn.stable;
		blockButtons = true;
		setTracking = false;
		restartCycle(now);
		buzzer.play(1, now);
		Serial.printf("[MODE] %s\n", autoSelected ? "AUTO" : "MANUAL");
	}
	if (travel != Travel::Idle)
	{
		updateTravel(now);
		return;
	}
	if (blockButtons)
	{
		stopMotor(now);
		if (allReleased() && modeBtn.raw == autoSelected)
			blockButtons = false;
		return;
	}
	if (modeBtn.raw != autoSelected)
	{
		stopMotor(now);
		return;
	}
	updateManual(now);
	if (setBtn.pressed)
	{
		setTracking = true;
		longHandled = false;
	}
	if (setTracking && setBtn.stable && setBtn.raw && !longHandled &&
		elapsed(now, setBtn.heldSince, HOLD_MS))
	{
		longHandled = true;
		if (!upBtn.raw && !downBtn.raw)
			longSet(now);
		else
		{
			buzzer.play(3, now, 230);
			Serial.println("[SET] Release UP/DOWN first");
		}
	}
	if (setBtn.released)
	{
		if (setTracking && !longHandled && !upBtn.raw && !downBtn.raw)
			shortSet(now);
		setTracking = false;
	}
}
void updateCycle(uint32_t now)
{
	if (!cycleActive || !autoSelected || calibration != Calibration::None ||
		commissioning || travel != Travel::Idle || blockButtons ||
		modeBtn.raw != autoSelected || motor != Direction::Stop ||
		anyRawButton() || !allReleased() || buzzer.busy())
		return;
	uint32_t interval = phase == Phase::Sit ? SIT_MS : STAND_MS;
	if (elapsed(now, phaseStart, interval))
	{
		startTravel(phase == Phase::Sit, true, now);
	}
}

// -------------------- Serial commissioning --------------------
void status(uint32_t now)
{
	Serial.printf("[STATUS] Mode=%s, cycle=%s, phase=%s, travel=%d, calibration=%d\n",
				  autoSelected ? "AUTO" : "MANUAL", cycleActive ? "ACTIVE" : "PAUSED",
				  phase == Phase::Sit ? "SIT" : "STAND", int(travel), int(calibration));
	if (sonar.fresh(now))
		Serial.printf("Sonar: %.2f cm, spread %.2f cm\n", sonar.height, sonar.spread);
	else
		Serial.println("Sonar: unavailable");
	if (poseKnown())
		Serial.printf("Estimated: %.2f cm, uncertainty budget %.2f cm\n", estimated, uncertainty);
	else
		Serial.println("Estimated: unknown; clear sonar and run sync in MANUAL");
	Serial.printf("Speed UP: %.3f cm/s, lag %.3f s; DOWN: %.3f cm/s, lag %.3f s; ready=%s\n",
				  speeds.up, speeds.upDelay, speeds.down, speeds.downDelay, speedsReady() ? "YES" : "NO");
	Serial.printf("Speed calibration: %s\n", speedRun.stage == SpeedStage::Idle ? "IDLE" : speedRun.stage == SpeedStage::Armed ? "ARMED (waiting for button)"
																					   : speedRun.stage == SpeedStage::Running ? "RUNNING"
																															   : "SETTLING");
	if (config.flags & HAVE_MIN)
		Serial.printf("Min: %.2f cm\n", config.minHeight);
	else
		Serial.println("Min: unset");
	if (config.flags & HAVE_MAX)
		Serial.printf("Max: %.2f cm\n", config.maxHeight);
	else
		Serial.println("Max: unset");
	if (presetsValid(config))
		Serial.printf("Sit: %.2f cm, stand: %.2f cm\n",
					  config.sittingHeight, config.standingHeight);
	else
		Serial.println("Presets: unset");
	if (cycleActive)
	{
		uint32_t span = phase == Phase::Sit ? SIT_MS : STAND_MS;
		uint32_t used = now - phaseStart;
		Serial.printf("Next transition in %lu seconds\n",
					  static_cast<unsigned long>(used < span ? (span - used) / 1000 : 0));
	}
	Serial.printf("Commissioning: %s\n", commissioning ? "ON" : "OFF");
}
void help()
{
	Serial.println("status | speed_up | speed_down | speed_cancel | sync | stop | help\ncommission | min | max | done | reset_limits | reset_presets | cancel_cal");
	Serial.println("Manual mode: speed_up at MIN, speed_down at MAX; hold direction to endpoint and release. Clear sonar for sync.");
}
void captureLimit(bool minimum, uint32_t now)
{
	if (!commissioning || autoSelected || motor != Direction::Stop ||
		anyRawButton() || !sonar.stable(now))
	{
		Serial.println("[LIMIT] Manual commissioning + stationary stable sonar required");
		buzzer.play(3, now, 230);
		return;
	}
	DeskConfig c = config;
	if (minimum)
	{
		c.minHeight = sonar.height;
		c.flags |= HAVE_MIN;
	}
	else
	{
		c.maxHeight = sonar.height;
		c.flags |= HAVE_MAX;
	}
	if ((c.flags & 3) == 3 && !limitsValid(c))
	{
		Serial.println("[LIMIT] Invalid range; not saved");
		buzzer.play(3, now, 230);
		return;
	}
	if (!presetsValid(c))
		c.flags &= ~HAVE_PRESETS;
	if (saveConfig(c))
	{
		invalidateRuntime();
		Serial.printf("[LIMIT] %s saved %.2f cm\n", minimum ? "MIN" : "MAX", sonar.height);
		buzzer.play(2, now);
	}
	else
		buzzer.play(3, now, 230);
}
void command(const char *cmd, uint32_t now)
{
	if (!strcmp(cmd, "status"))
	{ // avoid long serial output during movement
		if (motor == Direction::Stop && travel == Travel::Idle)
			status(now);
		return;
	}
	if (!strcmp(cmd, "stop"))
	{
		if (travel != Travel::Idle)
			cancelTravel(now, "Serial stop", false);
		else
		{
			stopMotor(now);
			speedRun.cancel();
			blockButtons = true;
			setTracking = false;
			restartCycle(now);
		}
		return;
	}
	if (!strcmp(cmd, "help"))
	{
		if (motor == Direction::Stop && travel == Travel::Idle)
			help();
		return;
	}
	if (motor != Direction::Stop || travel != Travel::Idle)
		return;
	if (!strcmp(cmd, "cancel_cal") && calibration != Calibration::None && !anyRawButton())
	{
		calibration = Calibration::None;
		temporarySit = NAN;
		restartCycle(now);
		buzzer.play(1, now);
		Serial.println("[CAL] Cancelled; previously saved presets retained");
		return;
	}
	if (autoSelected || modeBtn.raw || calibration != Calibration::None || anyRawButton())
	{
		Serial.println("[SERIAL] Configuration commands require idle MANUAL mode");
		return;
	}
	if (!strcmp(cmd, "speed_cancel"))
	{
		speedRun.cancel();
		Serial.println("[SPEED] Cancelled");
		return;
	}
	if (speedRun.stage != SpeedStage::Idle)
	{
		Serial.println("[SPEED] Finish or cancel active test first");
		return;
	}
	if (!strcmp(cmd, "speed_up"))
	{
		beginSpeed(true, now);
		return;
	}
	if (!strcmp(cmd, "speed_down"))
	{
		beginSpeed(false, now);
		return;
	}
	if (!strcmp(cmd, "sync"))
	{
		if (commissioning || !limitsValid(config) || !sonar.stable(now) ||
			!inRange(sonar.height, config.minHeight - 1, config.maxHeight + 1))
		{
			Serial.println("[SYNC] Clear sonar and wait for stable in-range reading");
			return;
		}
		anchorPose(sonar.height);
		if (writePose(true))
			Serial.printf("[SYNC] Anchored %.2f cm\n", estimated);
		else
			Serial.println("[NVS] Sync save failed");
		return;
	}
	if (!strcmp(cmd, "commission"))
	{
		commissioning = true;
		cycleActive = false;
		sonar.clearWindow();
		Serial.println("[LIMIT] Commissioning enabled; move manually and capture min/max");
	}
	else if (!strcmp(cmd, "min"))
		captureLimit(true, now);
	else if (!strcmp(cmd, "max"))
		captureLimit(false, now);
	else if (!strcmp(cmd, "done"))
	{
		if (!limitsValid(config))
		{
			Serial.println("[LIMIT] Both valid endpoints required");
			return;
		}
		commissioning = false;
		sonar.clearWindow();
		restartCycle(now);
		Serial.println("[LIMIT] Commissioning complete. Hold SET to calibrate presets.");
	}
	else if (!strcmp(cmd, "reset_limits"))
	{
		if (saveConfig(emptyConfig()))
		{
			invalidateRuntime();
			commissioning = true;
			sonar.clearWindow();
			restartCycle(now);
		}
		Serial.println("[LIMIT] Check status after reset");
	}
	else if (!strcmp(cmd, "reset_presets"))
	{
		DeskConfig c = config;
		c.flags &= ~HAVE_PRESETS;
		if (saveConfig(c))
		{
			restartCycle(now);
			Serial.println("[CAL] Presets erased");
		}
	}
	else
		help();
}
void serialPoll(uint32_t now)
{
	(void)now;
	static char line[48];
	static size_t len = 0;
	static bool overflow = false;
	// Bound input work so serial traffic cannot starve button braking.
	for (int i = 0; i < 16 && Serial.available(); ++i)
	{
		char c = Serial.read();
		if (c == '\r' || c == '\n')
		{
			if (len && !overflow)
			{
				line[len] = 0;
				command(line, millis());
			}
			len = 0;
			overflow = false;
		}
		else if (!overflow && len < sizeof(line) - 1)
			line[len++] = char(tolower((unsigned char)c));
		else
			overflow = true;
	}
}

// -------------------- Arduino entry points --------------------
void setup()
{
	outputInit(RELAY_UP, HIGH);
	outputInit(RELAY_DOWN, HIGH);
	outputInit(BUZZER_NEG, LOW);
	outputInit(BUZZER_POS, LOW);
	motorOffAt = millis();
	Serial.begin(115200);
	setBtn.begin();
	upBtn.begin();
	downBtn.begin();
	modeBtn.begin();
	autoSelected = modeBtn.stable;
	sonar.begin();
	loadConfig();
	loadRuntime();
	restartCycle(millis());
	buzzer.play(2, millis());
	Serial.println("\nSmart Desk v2.2 ready. No movement at boot.");
	help();
	status(millis());
}
void loop()
{
	uint32_t now = millis();
	trackMotor(now);
	setBtn.poll(now);
	upBtn.poll(now);
	downBtn.poll(now);
	modeBtn.poll(now);
	updateButtons(now);
	now = millis(); // Relay startup/stop may have included a blocking flash write.
	sonar.poll(now, travel != Travel::Idle, commissioning);
	updateSpeed(now);
	passiveTracking(millis());
	persistStoppedPose(millis());
	now = millis();
	buzzer.poll(now);
	updateCycle(now);
	serialPoll(millis());
	delay(1); // yield to the ESP32 scheduler; no waiting for echo or user input
}
