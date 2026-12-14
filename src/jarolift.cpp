#include <JaroliftController.h>
#include <shutter_position.h>
#include <basics.h>
#include <config.h>
#include <jarolift.h>
#include <mqtt.h>
#include <queue>
#include <timer.h>

#define MAX_CMD 20
#define SEND_CYCLE 500
// Position convention: 0% = closed, 100% = open (matches Home Assistant)
#define POS_OPEN 100
#define POS_CLOSE 0

static muTimer timerTimer = muTimer();
static const char *TAG = "JARO"; // LOG TAG
static bool jaroReady = false; // jarolift.begin() done (NVS/EEPROM for the device counter ready)

/** Channel label for log output: configured name, or "Ch N" fallback. */
static const char *chName(uint8_t ch) {
  static char buf[24];
  if (ch < 16 && config.jaro.ch_name[ch][0]) return config.jaro.ch_name[ch];
  snprintf(buf, sizeof(buf), "Ch %u", ch + 1u);
  return buf;
}

std::queue<JaroCommand> jaroCmdQueue;

JaroliftController jarolift;

/**
 * *******************************************************************
 * @brief   send shutter state (opening, closing, open, closed, stopped) via mqtt
 * @param   channel, state
 * @return  none
 * *******************************************************************/
static void mqttSendState(uint8_t channel, const char *state) {
  char topic[64];
  if (mqttIsConnected()) {
    snprintf(topic, sizeof(topic), "%s%d/state", addTopic("/status/shutter/"), channel + 1);
    mqttPublish(topic, state, true);
  }
}

/**
 * *******************************************************************
 * @brief   send estimated position while moving (state stays opening / closing)
 * @param   channel, position
 * @return  none
 * *******************************************************************/
void mqttSendMovingPosition(uint8_t channel, uint8_t position) {
  char topic[64];
  char pos[16];

  if (position > 100)
    position = 100;
  if (mqttIsConnected()) {
    itoa(position, pos, 10);
    snprintf(topic, sizeof(topic), "%s%d", addTopic("/status/shutter/"), channel + 1);
    mqttPublish(topic, pos, true);
  }
}

/**
 * *******************************************************************
 * @brief   send expected position and the resulting state via mqtt
 * @param   channel, position
 * @return  none
 * *******************************************************************/
void mqttSendPosition(uint8_t channel, uint8_t position) {
  if (position > 100)
    position = 100;
  mqttSendMovingPosition(channel, position);
  // closed / open only at the end positions, in between the shutter is stopped
  mqttSendState(channel, position == POS_CLOSE ? "closed" : (position == POS_OPEN ? "open" : "stopped"));
}

/**
 * *******************************************************************
 * @brief   send position and state of all enabled shutters via mqtt
 * @param   none
 * @return  none
 * *******************************************************************/
void mqttSendAllPositions() {
  for (uint8_t c = 0; c < 16; c++) {
    if (config.jaro.ch_enable[c]) {
      mqttSendPosition(c, shutterPosGet(c));
    }
  }
}

/** true if the position of this channel is tracked by travel time */
static bool isTracked(uint8_t channel) {
  return config.jaro.ch_enable[channel] && config.jaro.ch_travel_time[channel] != 0;
}

/**
 * *******************************************************************
 * @brief   shutter UP / DOWN / STOP was sent - update position tracking and mqtt
 * @param   channel
 * @return  none
 * *******************************************************************/
static void shutterMoveUp(uint8_t channel, uint32_t startMs = 0) {
  shutterPosNotifyUp(channel, startMs);
  if (isTracked(channel)) {
    // the final position is sent when the end-stop or target is reached
    mqttSendState(channel, "opening");
  } else {
    mqttSendPosition(channel, POS_OPEN);
  }
}

static void shutterMoveDown(uint8_t channel, uint32_t startMs = 0) {
  shutterPosNotifyDown(channel, startMs);
  if (isTracked(channel)) {
    mqttSendState(channel, "closing");
  } else {
    mqttSendPosition(channel, POS_CLOSE);
  }
}

static void shutterMoveStop(uint8_t channel) {
  shutterPosNotifyStop(channel);
  if (isTracked(channel)) {
    mqttSendPosition(channel, shutterPosGet(channel));
  }
}

/** call fn for every channel in the group mask */
static void forEachChannel(uint16_t group_mask, void (*fn)(uint8_t)) {
  for (uint8_t c = 0; c < 16; c++) {
    if (group_mask & (1 << c)) {
      fn(c);
    }
  }
}

/**
 * *******************************************************************
 * @brief   update tracked position after SHADE
 * @param   channel
 * @return  none
 * *******************************************************************/
static void shadePosUpdate(uint8_t channel) {
  // The motor drives to its stored shade position and stops by itself,
  // so we take over the configured shade position. Without this, the
  // position stays at 100% and Home Assistant would not send OPEN anymore.
  // Calibrated channels track the move, the final position is sent when it is reached.
  if (!isTracked(channel) || !shutterPosShade(channel, config.jaro.ch_shade_pos[channel])) {
    shutterPosForce(channel, config.jaro.ch_shade_pos[channel]);
    mqttSendPosition(channel, shutterPosGet(channel));
  }
}

/**
 * *******************************************************************
 * @brief   send opening / closing before SHADE is transmitted (~0.5s)
 * @param   channel
 * @return  none
 * *******************************************************************/
static void shadeStateUpdate(uint8_t channel) {
  if (!isTracked(channel))
    return;
  const int8_t pos = shutterPosGet(channel);
  const int8_t shade = config.jaro.ch_shade_pos[channel];
  if (pos != shade) {
    mqttSendState(channel, shade > pos ? "opening" : "closing");
  }
}

/**
 * *******************************************************************
 * @brief   send remote command via mqtt
 * @param   serial, function, rssi
 * @return  none
 * *******************************************************************/
void mqttSendRemote(uint32_t serial, int8_t function, uint16_t channel) {

  char fun[8];
  char chBIN[18];
  int pos = 0;
  for (int i = 15; i >= 0; i--) {
    chBIN[pos++] = ((channel >> i) & 1) ? '1' : '0';
    if (i == 8) {
      chBIN[pos++] = ' ';
    }
  }
  chBIN[pos] = '\0';

  switch (function) {
  case 0x2:
    snprintf(fun, sizeof(fun), "DOWN");
    break;
  case 0x3:
    snprintf(fun, sizeof(fun), "SHADE");
    break;
  case 0x4:
    snprintf(fun, sizeof(fun), "STOP");
    break;
  case 0x8:
    snprintf(fun, sizeof(fun), "UP");
    break;
  default:
    snprintf(fun, sizeof(fun), "0x%x", function);
    break;
  }

  // unknown as default
  const char *remoteName = "unknown";
  ESP_LOGD(TAG, "remote lookup: received serial=0x%06lx (>> 8)", serial >> 8);
  for (int i = 0; i < 16; i++) {
    if (!config.jaro.remote_enable[i]) continue;
    ESP_LOGD(TAG, "  slot %d: enabled, stored serial=0x%06lx, match=%s",
             i, config.jaro.remote_serial[i],
             (serial >> 8 == config.jaro.remote_serial[i]) ? "YES" : "no");
    if (serial >> 8 == config.jaro.remote_serial[i]) {
      remoteName = config.jaro.remote_name[i];

      // Only update the shutters that were actually addressed by the remote.
      // Multi-channel remotes (e.g. TDR16) send the selected channel(s) as a
      // bitmask - remote channel n maps to shutter n. A single-channel remote
      // always sends channel 1, so if that does not overlap with the mask,
      // the remote is assigned to other shutters and the whole mask applies.
      uint16_t target = config.jaro.remote_mask[i] & channel;
      if (target == 0 && channel == 0x0001) {
        target = config.jaro.remote_mask[i];
      }
      ESP_LOGD(TAG, "remote mask=0x%04x channel=0x%04x -> target=0x%04x", config.jaro.remote_mask[i], channel, target);

      for (int j = 0; j < 16; j++) {
        if (target & (1 << j)) {
          // Feed remote-triggered moves into the same time-based position
          // tracker used for our own commands, so a shutter operated
          // manually via remote (e.g. stopped mid-travel, then driven the
          // other way) keeps an accurate estimated position.
          switch (function) {
          case 0x2: // DOWN
            shutterMoveDown(j);
            break;
          case 0x8: // UP
            shutterMoveUp(j);
            break;
          case 0x4: // STOP
            shutterMoveStop(j);
            break;
          case 0x3: // SHADE
            shadeStateUpdate(j);
            shadePosUpdate(j);
            break;
          default:
            break;
          }
        }
      }
      break; // stop is first remote was found
    }
  }

  // name last - a log entry is limited to MAX_LOG_ENTRY, a long name must not cut off the channel
  ESP_LOGI(TAG, "remote signal | serial: 0x%08lx | cmd: %s | channel: 0x%04x | name: %s", serial, fun, channel, remoteName);

  if (mqttIsConnected()) {
    JsonDocument remoteJSON;
    remoteJSON["name"] = remoteName;
    remoteJSON["cmd"] = fun;
    remoteJSON["chBin"] = chBIN;
    remoteJSON["chDec"] = channel;

    char sendremoteJSON[255];
    serializeJson(remoteJSON, sendremoteJSON);

    char topic[64];
    snprintf(topic, sizeof(topic), "%s%08lx", addTopic("/status/remote/"), serial);

    mqttPublish(topic, sendremoteJSON, false);
  }
}

/**
 * *******************************************************************
 * @brief   add jarolift command to buffer
 * @param   type, channel
 * @return  none
 * *******************************************************************/
void jaroCmd(JaroCmdType type, uint8_t channel) {
  if (jaroCmdQueue.size() < MAX_CMD) {
    jaroCmdQueue.push({JaroCommand::SINGLE, {.single = {type, channel}}});
    ESP_LOGD(TAG, "add single cmd to buffer: %i, %i", type, channel + 1);
  } else {
    ESP_LOGE(TAG, "too many commands within too short time (queue size: %u)", (unsigned)jaroCmdQueue.size());
  }
}

void jaroCmd(JaroCmdGrpType type, uint16_t group_mask) {
  if (jaroCmdQueue.size() < MAX_CMD) {
    jaroCmdQueue.push({JaroCommand::GROUP, {.group = {type, group_mask}}});
    ESP_LOGD(TAG, "add group cmd to buffer: %i, %04X", type, group_mask);
  } else {
    ESP_LOGE(TAG, "too many commands within too short time (queue size: %u)", (unsigned)jaroCmdQueue.size());
  }
}

void jaroCmd(JaroCmdSrvType type, uint8_t channel) {
  if (jaroCmdQueue.size() < MAX_CMD) {
    jaroCmdQueue.push({JaroCommand::SERVICE, {.service = {type, channel}}});
    ESP_LOGD(TAG, "add service cmd to buffer: %i, %i", type, channel + 1);
  } else {
    ESP_LOGE(TAG, "too many commands within too short time (queue size: %u)", (unsigned)jaroCmdQueue.size());
  }
}

/**
 * *******************************************************************
 * @brief   Jarolift Setup function
 * @param   none
 * @return  none
 * *******************************************************************/
// Send CMD_STOP immediately, bypassing the 500ms command queue.
// Use only for time-critical position stops.
void jaroStopNow(uint8_t channel) {
  // Send stop RF telegram immediately, bypassing the 500ms queue.
  // Do NOT call shutterPosNotifyStop here – the caller (shutterPosUpdate)
  // updates the state itself immediately after this call.
  jarolift.cmdChannel(JaroliftController::CMD_STOP, channel);
  ESP_LOGI(TAG, "immediate STOP - channel: %s", chName(channel));
}

void jaroliftSetup() {

  // initialize
  ESP_LOGI(TAG, "initializing the CC1101 Transceiver");
  jarolift.setGPIO(config.gpio.sck, config.gpio.miso, config.gpio.mosi, config.gpio.cs, config.gpio.gdo0, config.gpio.gdo2);
  jarolift.setKeys(config.jaro.masterMSB, config.jaro.masterLSB);
  jarolift.setBaseSerial(config.jaro.serial);
  jarolift.setLegacyLearnMode(!config.jaro.learn_mode);
  jarolift.begin();
  jaroReady = true;

  if (jarolift.getCC1101State()) {
    ESP_LOGI(TAG, "CC1101 Transceiver connected!");
  } else {
    ESP_LOGE(TAG, "CC1101 Transceiver NOT connected!");
  }

  configApplyDevCnt(true); // device counter from an imported config.json, add it if missing
  ESP_LOGI(TAG, "read Device Counter from FLASH: %i", jarolift.getDeviceCounter());

  jarolift.setRemoteCallback(mqttSendRemote);
  shutterPosInit();
}

void jaroCmdReInit() { jaroliftSetup(); };
void jaroCmdSetDevCnt(uint16_t value) { jarolift.setDeviceCounter(value); };
uint16_t jaroGetDevCnt() { return jarolift.getDeviceCounter(); };
bool jaroIsReady() { return jaroReady; };
bool getCC1101State() { return jarolift.getCC1101State(); };
uint8_t jaroCcRead(uint8_t reg) { return jarolift.ccReadReg(reg); };
void jaroCcWrite(uint8_t reg, uint8_t value) { jarolift.ccWriteReg(reg, value); };
const char *jaroRxStat() { return jarolift.getRxStat(); };
uint8_t getCC1101Rssi() { return jarolift.getRssi(); }

/**
 * *******************************************************************
 * @brief   execute jarolift commands from buffer
 * @param   type, channel
 * @return  none
 * *******************************************************************/
void processJaroCommands() {
  if (!jaroCmdQueue.empty()) {
    JaroCommand cmd = jaroCmdQueue.front();

    if (cmd.cmdType == JaroCommand::SINGLE) {
      switch (cmd.single.type) {
      case CMD_UP:
        jarolift.cmdChannel(JaroliftController::CMD_UP, cmd.single.channel);
        shutterMoveUp(cmd.single.channel, jarolift.getTxStartMs());
        ESP_LOGI(TAG, "execute cmd: UP - channel: %s", chName(cmd.single.channel));
        break;
      case CMD_DOWN:
        jarolift.cmdChannel(JaroliftController::CMD_DOWN, cmd.single.channel);
        shutterMoveDown(cmd.single.channel, jarolift.getTxStartMs());
        ESP_LOGI(TAG, "execute cmd: DOWN - channel: %s", chName(cmd.single.channel));
        break;
      case CMD_STOP:
        jarolift.cmdChannel(JaroliftController::CMD_STOP, cmd.single.channel);
        shutterMoveStop(cmd.single.channel);
        ESP_LOGI(TAG, "execute cmd: STOP - channel: %s", chName(cmd.single.channel));
        break;
      case CMD_SET_SHADE:
        jarolift.cmdChannel(JaroliftController::CMD_SET_SHADE, cmd.single.channel);
        // the motor stores its current position as shade position - remember it as well
        if (config.jaro.ch_travel_time[cmd.single.channel] != 0) {
          config.jaro.ch_shade_pos[cmd.single.channel] = shutterPosGet(cmd.single.channel);
        }
        ESP_LOGI(TAG, "execute cmd: SETSHADE - channel: %s | shade position: %d%%", chName(cmd.single.channel),
                 config.jaro.ch_shade_pos[cmd.single.channel]);
        break;
      case CMD_SHADE:
        // A second SHADE would hit the running motor and act as STOP first
        // (e.g. window contact reports open and tilted one after the other).
        if (shutterIsShading(cmd.single.channel)) {
          ESP_LOGI(TAG, "SHADE ignored - channel: %s is already moving to shade position", chName(cmd.single.channel));
          break;
        }
        shadeStateUpdate(cmd.single.channel);
        jarolift.cmdChannel(JaroliftController::CMD_SHADE, cmd.single.channel);
        shadePosUpdate(cmd.single.channel);
        ESP_LOGI(TAG, "execute cmd: SHADE - channel: %s", chName(cmd.single.channel));
        break;
      }
    } else if (cmd.cmdType == JaroCommand::GROUP) {
      switch (cmd.group.type) {
      case CMD_GRP_UP:
        jarolift.cmdGroup(JaroliftController::CMD_UP, cmd.group.group_mask);
        ESP_LOGI(TAG, "execute group cmd: UP - mask: %04X", cmd.group.group_mask);
        forEachChannel(cmd.group.group_mask, [](uint8_t ch) { shutterMoveUp(ch, jarolift.getTxStartMs()); });
        break;
      case CMD_GRP_DOWN:
        jarolift.cmdGroup(JaroliftController::CMD_DOWN, cmd.group.group_mask);
        ESP_LOGI(TAG, "execute group cmd: DOWN - mask: %04X", cmd.group.group_mask);
        forEachChannel(cmd.group.group_mask, [](uint8_t ch) { shutterMoveDown(ch, jarolift.getTxStartMs()); });
        break;
      case CMD_GRP_STOP:
        jarolift.cmdGroup(JaroliftController::CMD_STOP, cmd.group.group_mask);
        ESP_LOGI(TAG, "execute group cmd: STOP - mask: %04X", cmd.group.group_mask);
        forEachChannel(cmd.group.group_mask, shutterMoveStop);
        break;
      case CMD_GRP_SHADE: {
        // skip only if every channel of the group is already moving to its shade position
        bool allShading = cmd.group.group_mask != 0;
        for (uint8_t c = 0; c < 16; c++) {
          if ((cmd.group.group_mask & (1 << c)) && !shutterIsShading(c))
            allShading = false;
        }
        if (allShading) {
          ESP_LOGI(TAG, "group SHADE ignored - mask: %04X is already moving to shade position", cmd.group.group_mask);
          break;
        }
      }
        forEachChannel(cmd.group.group_mask, shadeStateUpdate);
        jarolift.cmdGroup(JaroliftController::CMD_SHADE, cmd.group.group_mask);
        forEachChannel(cmd.group.group_mask, shadePosUpdate);
        ESP_LOGI(TAG, "execute group cmd: SHADE - mask: %04X", cmd.group.group_mask);
        break;
      }
    } else if (cmd.cmdType == JaroCommand::SERVICE) {
      switch (cmd.service.type) {
      case CMD_LEARN:
        jarolift.cmdLearn(cmd.service.channel);
        ESP_LOGI(TAG, "execute service cmd: CMD_LEARN - channel: %s", chName(cmd.service.channel));
        break;
      case CMD_UNLEARN:
        jarolift.cmdUnlearn(cmd.service.channel);
        ESP_LOGI(TAG, "execute service cmd: CMD_UNLEARN - channel: %s", chName(cmd.service.channel));
        break;
      case CMD_SET_END_POINT_UP:
        jarolift.cmdSetEndPointUp(cmd.service.channel);
        ESP_LOGI(TAG, "execute service cmd: SET_END_POINT_UP - channel: %s", chName(cmd.service.channel));
        break;
      case CMD_DEL_END_POINT_UP:
        jarolift.cmdDeleteEndPointUp(cmd.service.channel);
        ESP_LOGI(TAG, "execute service cmd: CMD_DEL_END_POINT_UP - channel: %s", chName(cmd.service.channel));
        break;
      case CMD_SET_END_POINT_DOWN:
        jarolift.cmdSetEndPointDown(cmd.service.channel);
        ESP_LOGI(TAG, "execute service cmd: SET_END_POINT_DOWN - channel: %s", chName(cmd.service.channel));
        break;
      case CMD_DEL_END_POINT_DOWN:
        jarolift.cmdDeleteEndPointDown(cmd.service.channel);
        ESP_LOGI(TAG, "execute service cmd: CMD_DEL_END_POINT_DOWN - channel: %s", chName(cmd.service.channel));
        break;
      }
    }

    jaroCmdQueue.pop();
  }
}

/**
 * *******************************************************************
 * @brief   jarolift cyclic function
 * @param   none
 * @return  none
 * *******************************************************************/
void jaroliftCyclic() {

  // send at most one command per SEND_CYCLE, but the first one after a pause right away
  static uint32_t lastSendMs = 0;
  if (!jaroCmdQueue.empty() && millis() - lastSendMs >= SEND_CYCLE) {
    lastSendMs = millis();
    processJaroCommands();
  }

  // Queue watchdog: the queue drains one entry per SEND_CYCLE, so it can never
  // legitimately stay non-empty without shrinking for long. If it does, it is
  // stuck/corrupted - log it and reset it instead of rejecting every new command.
  static size_t   wdLastSize = 0;
  static uint32_t wdSinceMs  = 0;
  const size_t qSize = jaroCmdQueue.size();
  if (qSize == 0 || qSize < wdLastSize) {
    wdSinceMs = millis();
  } else if (millis() - wdSinceMs > (MAX_CMD + 4) * SEND_CYCLE) {
    ESP_LOGE(TAG, "command queue stuck (size: %u) - resetting queue", (unsigned)qSize);
    std::queue<JaroCommand>().swap(jaroCmdQueue);
    wdSinceMs = millis();
  }
  wdLastSize = jaroCmdQueue.size();

  // Position tracking: Zielposition prüfen und ggf. stoppen
  static uint32_t lastPosCheck = 0;
  if (millis() - lastPosCheck >= 100) {
    lastPosCheck = millis();
    shutterPosUpdate([](JaroCmdType t, uint8_t ch){ jaroCmd(t, ch); });
    // Only persist position when stopped to avoid triggering config saves every 100ms
    for (int i = 0; i < 16; i++) {
      if (config.jaro.ch_enable[i] && !shutterIsMoving(i))
        config.jaro.ch_last_pos[i] = shutterPosGet(i);
    }
  }

  if (timerTimer.cycleTrigger(10000)) {
    timerCyclic();
  }

  jarolift.loop();
}