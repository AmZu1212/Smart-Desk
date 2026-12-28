/*
 * Smart Desk | ESP32 Arduino / PlatformIO
 * Wiring verified in hardware smoke test.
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
constexpr uint32_t MAX_TARGET_RUN_MS = 45000, STALL_MS = 3000;
constexpr uint32_t SONAR_PERIOD_MS = 70, SONAR_STALE_MS = 350;
constexpr uint32_t SETTLE_MS = 450, WARNING_PAUSE_MS = 3000;
constexpr float SLOT_CM = 1.0f, ARRIVAL_CM = 2.0f, LIMIT_MARGIN_CM = 3.0f;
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
uint32_t motorOffAt = 0;
void stopMotor(uint32_t now)
{
	outputWrite(RELAY_UP, HIGH);
	outputWrite(RELAY_DOWN, HIGH);
	if (motor != Direction::Stop)
		motorOffAt = now;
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
		stopMotor(now);
	if (!elapsed(now, motorOffAt, RELAY_GAP_MS))
		return;
	outputWrite(RELAY_UP, HIGH);
	outputWrite(RELAY_DOWN, HIGH);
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
		if (!inRange(raw, SENSOR_MIN_CM, SENSOR_MAX_CM))
			return;
		if (!commissioning && limitsValid(config) &&
			!inRange(raw, config.minHeight - LIMIT_MARGIN_CM, config.maxHeight + LIMIT_MARGIN_CM))
			return;
		// Reset the filter only when not travelling to a target.
		if (count && elapsed(now, lastAccepted, SONAR_STALE_MS))
		{
			if (targeting)
				return;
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
float temporarySit = NAN, target = NAN, startHeight = NAN, bestError = INFINITY;
Direction targetDirection = Direction::Stop;
uint32_t phaseStart = 0, travelStart = 0, progressAt = 0, settleAt = 0;
uint32_t warningQuietAt = 0;
bool warningQuiet = false;
bool autoWaiting = false;
uint32_t autoWaitSince = 0;

void restartCycle(uint32_t now)
{
	phase = Phase::Sit;
	phaseStart = now;
	autoWaiting = false;
	cycleActive = autoSelected && calibration == Calibration::None &&
				  presetsValid(config) && !commissioning;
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
	buzzer.play(fault ? 3 : 1, now, fault ? 230 : 85);
	Serial.printf("[TRAVEL] %s: %s\n", fault ? "FAULT" : "CANCELLED", reason);
}
void finishTravel(uint32_t now)
{
	bool scheduled = scheduledTravel, standing = targetStand;
	clearTravel(now);
	if (scheduled && autoSelected)
	{
		phase = standing ? Phase::Stand : Phase::Sit;
		phaseStart = now;
		autoWaiting = false;
	}
	buzzer.play(2, now);
	Serial.println("[TRAVEL] Target reached");
}
bool startTravel(bool standing, bool scheduled, uint32_t now)
{
	if (!presetsValid(config) || commissioning || !sonar.stable(now))
	{
		Serial.println("[TRAVEL] Requires saved presets and a stable sonar reading");
		buzzer.play(3, now, 230);
		if (scheduled)
			restartCycle(now);
		return false;
	}
	targetStand = standing;
	scheduledTravel = scheduled;
	target = standing ? config.standingHeight : config.sittingHeight;
	if (fabsf(target - sonar.height) <= SLOT_CM)
	{
		finishTravel(now);
		return true;
	}
	if (scheduled)
	{
		travel = Travel::Warning;
		warningQuiet = false;
		buzzer.play(2, now, 150, 150);
		Serial.println("[AUTO] Movement in 3 seconds after warning");
	}
	else
	{
		travel = Travel::Warning;
		warningQuiet = true;
		// A short confirmation beep, then start when buttons are released.
		warningQuietAt = now;
		buzzer.play(1, now);
	}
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
		if (!sonar.fresh(now))
		{
			cancelTravel(now, "Sonar lost before movement", true);
			return;
		}
		if (scheduledTravel)
		{
			if (buzzer.busy())
				return;
			if (!warningQuiet)
			{
				warningQuiet = true;
				warningQuietAt = now;
			}
			if (!elapsed(now, warningQuietAt, WARNING_PAUSE_MS))
				return;
		}
		else if (buzzer.busy())
			return;
		if (!sonar.stable(now))
		{
			cancelTravel(now, "Unstable height before movement", true);
			return;
		}
		startHeight = sonar.height;
		bestError = fabsf(target - startHeight);
		if (bestError <= SLOT_CM)
		{
			finishTravel(now);
			return;
		}
		targetDirection = target > startHeight ? Direction::Up : Direction::Down;
		progressAt = travelStart = now;
		travel = Travel::Moving;
		Serial.printf("[TRAVEL] %.1f -> %.1f cm\n", startHeight, target);
	}
	if (travel == Travel::Moving)
	{
		if (!sonar.fresh(now))
		{
			cancelTravel(now, "Sonar timeout/obstruction", true);
			return;
		}
		if (elapsed(now, travelStart, MAX_TARGET_RUN_MS))
		{
			cancelTravel(now, "Travel timeout", true);
			return;
		}
		float error = fabsf(target - sonar.height);
		bool crossed = targetDirection == Direction::Up ? sonar.height >= target : sonar.height <= target;
		if (error <= SLOT_CM || crossed)
		{
			stopMotor(now);
			travel = Travel::Settling;
			settleAt = now;
			return;
		}
		bool wrongWay = targetDirection == Direction::Up ? sonar.height < startHeight - 2.5f : sonar.height > startHeight + 2.5f;
		if (wrongWay || !inRange(sonar.height, config.minHeight - LIMIT_MARGIN_CM,
								 config.maxHeight + LIMIT_MARGIN_CM))
		{
			cancelTravel(now, "Direction or physical range mismatch", true);
			return;
		}
		if (error < bestError - 0.5f)
		{
			bestError = error;
			progressAt = now;
		}
		if (elapsed(now, progressAt, STALL_MS))
		{
			cancelTravel(now, "No measured progress", true);
			return;
		}
		drive(targetDirection, now);
	}
	if (travel == Travel::Settling)
	{
		if (!sonar.fresh(now))
		{
			cancelTravel(now, "No final height", true);
			return;
		}
		if (!elapsed(now, settleAt, SETTLE_MS))
			return;
		if (fabsf(target - sonar.height) <= ARRIVAL_CM)
			finishTravel(now);
		else
			cancelTravel(now, "Final position outside tolerance; no retry", true);
	}
}

void longSet(uint32_t now)
{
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
	restartCycle(now);
	buzzer.play(2, now);
	Serial.println("[CAL] Both presets saved");
}
void shortSet(uint32_t now)
{
	if (calibration != Calibration::None || commissioning)
	{
		Serial.println("[SET] Hold SET to capture calibration height");
		return;
	}
	if (!presetsValid(config) || !sonar.stable(now))
	{
		buzzer.play(3, now, 230);
		Serial.println("[SET] Calibrate or wait for stable sonar");
		return;
	}
	float sitError = fabsf(sonar.height - config.sittingHeight);
	float standError = fabsf(sonar.height - config.standingHeight);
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
	if (blockButtons || setBtn.raw || setBtn.stable)
	{
		stopMotor(now);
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
	{
		autoWaiting = false;
		return;
	}
	uint32_t interval = phase == Phase::Sit ? SIT_MS : STAND_MS;
	if (elapsed(now, phaseStart, interval))
	{
		// Defer while user is adjusting or sensor is temporarily settling.
		// If still unavailable after five seconds, reset cycle with a fault.
		if (!sonar.stable(now))
		{
			if (!autoWaiting)
			{
				autoWaiting = true;
				autoWaitSince = now;
			}
			if (!elapsed(now, autoWaitSince, 5000))
				return;
		}
		autoWaiting = false;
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
		Serial.printf("Height: %.2f cm, spread %.2f cm\n", sonar.height, sonar.spread);
	else
		Serial.println("Height: unavailable");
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
	Serial.println("status | commission | min | max | done | reset_limits | reset_presets | cancel_cal | stop | help");
	Serial.println("Manual mode: commission, manually move to endpoints, capture min/max, done.");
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
				command(line, now);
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
	restartCycle(millis());
	buzzer.play(2, millis());
	Serial.println("\nSmart Desk ready. No movement at boot.");
	help();
	status(millis());
}
void loop()
{
	uint32_t now = millis();
	setBtn.poll(now);
	upBtn.poll(now);
	downBtn.poll(now);
	modeBtn.poll(now);
	updateButtons(now);
	sonar.poll(now, travel != Travel::Idle, commissioning);
	buzzer.poll(now);
	updateCycle(now);
	serialPoll(now);
	delay(1); // yield to the ESP32 scheduler; no waiting for echo or user input
}
