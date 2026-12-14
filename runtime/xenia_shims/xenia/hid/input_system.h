// Bakugan shim: the ImGui overlay's gamepad navigation is not used.
#pragma once

#include "xenia/hid/input.h"
#include "xenia/xbox.h"

namespace xe {
namespace hid {

class InputSystem {
 public:
  X_RESULT GetCapabilities(uint32_t, uint32_t, X_INPUT_CAPABILITIES*) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  X_RESULT GetState(uint32_t, uint32_t, X_INPUT_STATE*) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
};

}  // namespace hid
}  // namespace xe
