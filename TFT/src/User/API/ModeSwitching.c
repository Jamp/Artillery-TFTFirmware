#include "ModeSwitching.h"
#include "includes.h"

static bool modeFreshBoot = true;

bool modeSwitching = false;

#define KLIPPER_STATE_MSG_MAX_LEN 100
#define KLIPPER_SILENCE_TIMEOUT   15000  // ms without any heartbeat before the host is considered lost

typedef enum
{
  KLIPPER_STATE_UNKNOWN = 0,  // no "//klipper_state:" line received (e.g. adapter without heartbeat)
  KLIPPER_STATE_STARTUP,
  KLIPPER_STATE_READY,
  KLIPPER_STATE_SHUTDOWN,
  KLIPPER_STATE_ERROR,
  KLIPPER_STATE_DISCONNECTED,
} KLIPPER_STATE;

static const char * const klipperStateNames[] = {"", "startup", "ready", "shutdown", "error", "disconnected"};

static struct
{
  KLIPPER_STATE state;
  char message[KLIPPER_STATE_MSG_MAX_LEN + 1];
  bool heartbeatSeen;          // silence detection is enabled only for adapters sending the heartbeat
  uint32_t heartbeatTimestamp;
  uint16_t changeCount;        // incremented on each state/message change to trigger the redraw
} klipper;

// parse "<state>" or "<state>:<message>" (the text after "//klipper_state:"), ignoring malformed lines
void klipperStateParse(const char * stateLine)
{
  size_t stateLen = strcspn(stateLine, ":\r\n");
  KLIPPER_STATE newState = KLIPPER_STATE_UNKNOWN;

  for (uint8_t i = KLIPPER_STATE_STARTUP; i < COUNT(klipperStateNames); i++)
  {
    if (strlen(klipperStateNames[i]) == stateLen && strncmp(stateLine, klipperStateNames[i], stateLen) == 0)
      newState = (KLIPPER_STATE)i;
  }

  if (newState == KLIPPER_STATE_UNKNOWN)
    return;

  char newMessage[KLIPPER_STATE_MSG_MAX_LEN + 1] = "";

  if (stateLine[stateLen] == ':')
  {
    const char * message = stateLine + stateLen + 1;

    strncpy_no_pad(newMessage, message, MIN(strcspn(message, "\r\n"), KLIPPER_STATE_MSG_MAX_LEN) + 1);
  }

  klipper.heartbeatSeen = true;
  klipper.heartbeatTimestamp = OS_GetTimeMs();

  if (newState != klipper.state || strcmp(newMessage, klipper.message) != 0)
  {
    klipper.state = newState;
    strcpy(klipper.message, newMessage);
    klipper.changeCount++;
  }
}

static bool klipperIsBlockingUI(void)
{
  return klipper.state != KLIPPER_STATE_UNKNOWN && klipper.state != KLIPPER_STATE_READY;
}

void loopCheckKlipperState(void)
{
  if (klipper.heartbeatSeen && infoHost.connected && OS_GetTimeMs() - klipper.heartbeatTimestamp > KLIPPER_SILENCE_TIMEOUT)
  {
    // same handling as a "Reset Software" notification
    klipper.state = KLIPPER_STATE_DISCONNECTED;
    klipper.message[0] = '\0';
    klipper.changeCount++;
    InfoHost_Init(false);
    initMachineSettings();
  }

  if (klipperIsBlockingUI() && MENU_IS_NOT(menuWaitHost))
  {
    infoMenu.cur = 0;
    REPLACE_MENU(menuWaitHost);
  }
}

static bool klipperCanRestart(void)
{
  return klipper.state == KLIPPER_STATE_SHUTDOWN || klipper.state == KLIPPER_STATE_ERROR;
}

static void waitHostDraw(const BUTTON * restartButton)
{
  const int16_t titleY = (LCD_HEIGHT - BYTE_HEIGHT) / 2 - BYTE_HEIGHT * 2;

  GUI_Clear(infoSettings.bg_color);
  GUI_SetColor(infoSettings.font_color);

  switch (klipper.state)
  {
    case KLIPPER_STATE_STARTUP:
      GUI_DispStringCenter(LCD_WIDTH / 2, titleY, LABEL_KLIPPER_STARTING);
      break;

    case KLIPPER_STATE_SHUTDOWN:
      GUI_DispStringCenter(LCD_WIDTH / 2, titleY, LABEL_KLIPPER_SHUTDOWN);
      break;

    case KLIPPER_STATE_ERROR:
      GUI_DispStringCenter(LCD_WIDTH / 2, titleY, LABEL_KLIPPER_ERROR);
      break;

    default:
      GUI_DispStringCenter(LCD_WIDTH / 2, titleY, LABEL_WAITING_HOST);
      break;
  }

  if (klipper.message[0] != '\0')
    GUI_DispStringInRect(BYTE_WIDTH, titleY + BYTE_HEIGHT * 2, LCD_WIDTH - BYTE_WIDTH, restartButton->rect.y0 - BYTE_HEIGHT,
                         (uint8_t *)klipper.message);

  if (klipperCanRestart())
    GUI_DrawButton(restartButton, 0);
}

// shown instead of the home screen (with its "No printer attached!" reminder) until the host answers a
// temperature query and Klipper (if reported by serial-tft-adapter) is ready: on boot, while the Orange Pi
// boots, while Klipper is starting/shut down/in error and after the host disconnects (InfoHost_Init(false),
// e.g. serial-tft-adapter sends "Reset Software" when Klipper restarts or Moonraker stops)
void menuWaitHost(void)
{
  static const GUI_RECT restartRect = {LCD_WIDTH / 2 - 90, LCD_HEIGHT - SPACE_Y - 5 - POPUP_BUTTON_HEIGHT,
                                       LCD_WIDTH / 2 + 90, LCD_HEIGHT - SPACE_Y - 5};
  static char restartText[MAX_LANG_LABEL_LENGTH];
  const BUTTON restartButton = {restartRect, (uint8_t *)restartText, 5, 1, DARKGREEN, DARKGREEN, MAT_LOWWHITE, DARKGREEN, WHITE, DARKGREEN};
  uint16_t drawnChangeCount = klipper.changeCount;

  loadLabelText((uint8_t *)restartText, LABEL_RESTART_KLIPPER);
  TS_ReDrawIcon = NULL;
  waitHostDraw(&restartButton);

  while (MENU_IS(menuWaitHost))
  {
    if (drawnChangeCount != klipper.changeCount)
    {
      drawnChangeCount = klipper.changeCount;
      waitHostDraw(&restartButton);
    }

    if (klipperCanRestart() && KEY_GetValue(1, &restartRect) == 0)
      storeCmd("FIRMWARE_RESTART\n");

    if (infoHost.connected && !klipperIsBlockingUI())
    {
      if (infoSettings.status_screen == 1)  // if Status Screen menu is selected
        REPLACE_MENU(menuStatus);
      else
        REPLACE_MENU(menuMain);  // classic UI
    }

    loopProcess();
  }
}

// change UI mode
void Mode_Switch(void)
{
  int8_t nowMode = GET_BIT(infoSettings.mode, 0);  // Marlin mode or Touch mode
  infoMenu.cur = 0;

  HW_InitMode(nowMode);

  switch (nowMode)
  {
    case MODE_SERIAL_TSC:
      GUI_RestoreColorDefault();

      // always init the machine settings to restart the temperature polling
      // process needed by parseAck() function to establish the connection
      initMachineSettings();

      REPLACE_MENU(menuWaitHost);  // home screen is opened once Klipper answers (see menuWaitHost)

      #ifdef SHOW_BTT_BOOTSCREEN
        if (modeFreshBoot)
        {
          uint32_t startUpTime = OS_GetTimeMs();

          LOGO_ReadDisplay();
          TASK_LOOP_WHILE(OS_GetTimeMs() - startUpTime < BTT_BOOTSCREEN_TIME);  // display logo BTT_BOOTSCREEN_TIME ms
          modeFreshBoot = false;
        }
      #endif
      break;
  }
}

void Mode_CheckSwitching(void)
{
  // we must always call Touch_Enc_ReadPen() and LCD_Enc_ReadBtn() first just to always update their internal timers
  // when an encoder/touch button is pressed or released (avoiding the Mode menu is displayed by mistake when aborting
  // a print in Marlin mode with infoSettings.serial_always_on enabled)
  bool btnPressed = Touch_Enc_ReadPen(MODE_SWITCHING_INTERVAL);

  #if LCD_ENCODER_SUPPORT
    btnPressed |= LCD_Enc_ReadBtn(MODE_SWITCHING_INTERVAL);
  #endif

  // NOTE: leave this check after Touch_Enc_ReadPen() was called to allow the Smart Home feature to work properly
  //       when infoSettings.mode is set to a blocked mode
  if (infoSettings.mode >= MODE_COUNT)  // if blocked mode, then exit
    return;

  // do not change mode if printing from any source or is already waiting mode selection
  if (isPrinting() || isPrintingFromOnboard() || modeSwitching)
    return;

  if (MENU_IS(menuMode))
    return;

  if (btnPressed)
    OPEN_MENU(menuMode);
}
