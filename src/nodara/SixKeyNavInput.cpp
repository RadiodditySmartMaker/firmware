#include "SixKeyNavInput.h"
#include "GpioteOverride.h"
#include "NavCombos.h"

#if defined(Nodara)

#include "FSCommon.h"
#include "SPILock.h"
#include "configuration.h"
#include <nrf_gpio.h> // nrf_gpio_cfg_sense_input (HAL, header-only)

SixKeyNavInput *sixKeyNavInput = nullptr;

// File-local singleton pointer used by the static ISR.
static SixKeyNavInput *s_instance = nullptr;

// ---------------------------------------------------------------------------
// Navigation button table: Up / Down / Left / Right / Enter
// Indexed 0-4 to match _nav[].
// ---------------------------------------------------------------------------
static const struct {
    uint8_t pin;
    input_broker_event evt;
    const char *name;
} NAV_TABLE[BTN_NUM_MAX] = {
    {PIN_BUTTON_UP, INPUT_BROKER_UP, "Up"},
    {PIN_BUTTON_DOWN, INPUT_BROKER_DOWN, "Down"},
    {PIN_BUTTON_LEFT, INPUT_BROKER_LEFT, "Left"},
    {PIN_BUTTON_RIGHT, INPUT_BROKER_RIGHT, "Right"},
    {PIN_BUTTON_ENTER, INPUT_BROKER_SELECT, "Enter"},
    {PIN_BUTTON_FN, INPUT_BROKER_CANCEL, "Cancel"}
};

// Swap exchanges Select and Cancel only. The Fn combo stays on physical F5.
static volatile bool abSwapped = false;
static const char AB_SWAP_FILE[] = "/prefs/nodara_ab_swap";

static input_broker_event mappedEvent(int i)
{
    const input_broker_event evt = NAV_TABLE[i].evt;
    if (!abSwapped)
        return evt;
    if (evt == INPUT_BROKER_SELECT)
        return INPUT_BROKER_CANCEL;
    if (evt == INPUT_BROKER_CANCEL)
        return INPUT_BROKER_SELECT;
    return evt;
}

static void loadAbSwap()
{
#ifdef FSCom
    concurrency::LockGuard guard(spiLock);
    auto file = FSCom.open(AB_SWAP_FILE, FILE_O_READ);
    if (!file)
        return;
    uint8_t v = 0;
    if (file.read(&v, 1) == 1)
        abSwapped = (v == 1);
    file.close();
#endif
}

bool sixKeyAbSwapped()
{
    return abSwapped;
}

void sixKeySetAbSwapped(bool swapped)
{
    abSwapped = swapped;
#ifdef FSCom
    {
        concurrency::LockGuard guard(spiLock);
        FSCom.mkdir("/prefs");
        // FILE_O_WRITE appends on nRF52 LittleFS, so replace the file instead of extending it.
        if (FSCom.exists(AB_SWAP_FILE))
            FSCom.remove(AB_SWAP_FILE);
        auto file = FSCom.open(AB_SWAP_FILE, FILE_O_WRITE);
        if (file) {
            uint8_t v = swapped ? 1 : 0;
            file.write(&v, 1);
            file.flush();
            file.close();
        } else {
            LOG_WARN("A/B swap flag not saved");
        }
    }
#endif
    LOG_INFO("A/B keys %s", swapped ? "swapped" : "default");
}

// ---------------------------------------------------------------------------
SixKeyNavInput::SixKeyNavInput() : concurrency::OSThread("SixKeyNav")
{
    _originName = "SixKeyNav";
}

// ---------------------------------------------------------------------------
// Shared PORT-event callback for all 6 button pins.
// ---------------------------------------------------------------------------
static void gpiotePortHandler()
{
    if (!s_instance)
        return;
    s_instance->captureSnapshotFromISR();
    s_instance->setIntervalFromNow(0);
    runASAP = true;
    BaseType_t higherWake = 0;
    concurrency::mainDelay.interruptFromISR(&higherWake);
}

// ---------------------------------------------------------------------------
// Called from the ISR (gpiotePortHandler) with interrupts masked.
// ---------------------------------------------------------------------------
void SixKeyNavInput::captureSnapshotFromISR()
{
    for (int i = 0; i < BTN_NUM_MAX; i++) {
        if (digitalRead(NAV_TABLE[i].pin) == PIN_BTN_ACTIVE) {
            if (!btn_state[i].press) {
                btn_state[i].press = true;
            }
        } else {
            if (btn_state[i].press) {
                btn_state[i].press = false;
                btn_state[i].release = true;
            }
        }
    }
}

// ---------------------------------------------------------------------------
bool SixKeyNavInput::init()
{
    s_instance = this;
    memset(btn_state, 0, sizeof(btn_state));
    lastTime = 0;
    loadAbSwap();

    for (int i = 0; i < BTN_NUM_MAX; i++) {
        registerGpiotePortPin(NAV_TABLE[i].pin);
    }

    enableGpiotePortCallback(gpiotePortHandler);

    inputBroker->registerSource(this);

    // Start dormant; the ISR will call setIntervalFromNow(0) on the first edge.
    setInterval(INT32_MAX);

    LOG_INFO("SixKeyNavInput: PORT-event init");
    return true;
}

// ---------------------------------------------------------------------------
void SixKeyNavInput::fireEvent(input_broker_event evt)
{
    InputEvent e = {};
    e.source = _originName;
    e.inputEvent = evt;
    this->notifyObservers(&e);
}

// ---------------------------------------------------------------------------
void SixKeyNavInput::fireKbEvent(uint8_t kbchar)
{
    InputEvent e = {};
    e.source = _originName;
    e.inputEvent = INPUT_BROKER_NONE;
    e.kbchar = kbchar;
    this->notifyObservers(&e);
}

// ---------------------------------------------------------------------------
// Called by the OSThread scheduler after an ISR wakes us, or periodically
// ---------------------------------------------------------------------------
int32_t SixKeyNavInput::runOnce()
{
    uint32_t now = millis();

    for (int i = 0; i < BTN_NUM_MAX; i++) {
        if (btn_state[i].release) {
            btn_state[i].release = false;
            if (now > lastTime + DEBOUNCE_MS) {
                lastTime = now;

                if (btn_state[BTN_NUM_MAX - 1].press) {
                    LOG_INFO("Fn + %s combo", NAV_TABLE[i].name);
                    btn_state[BTN_NUM_MAX - 1].press = false;
                    btn_state[BTN_NUM_MAX - 1].release = false;
                    switch (NAV_TABLE[i].evt) {
                    case INPUT_BROKER_UP:
                        navComboUp();
                        break;
                    case INPUT_BROKER_DOWN:
                        navComboDown();
                        break;
                    case INPUT_BROKER_LEFT:
                        navComboLeft();
                        break;
                    case INPUT_BROKER_RIGHT:
                        navComboRight();
                        break;
                    case INPUT_BROKER_SELECT:
                        navComboEnter();
                        break;
                    default:
                        break;
                    }
                } else {
                    LOG_INFO("%s BTN release", NAV_TABLE[i].name);
                    fireEvent(mappedEvent(i));
                }
            } else {
                LOG_INFO("%s BTN skip", NAV_TABLE[i].name);
            }
        }
    }

    bool ret = false;
    for (int i = 0; i < BTN_NUM_MAX; i++) {
        if (now <= lastTime + DEBOUNCE_MS) {
            ret = true;
            break;
        }
    }

    return (ret ? DEBOUNCE_MS/2 : INT32_MAX);
}

#endif // Nodara
