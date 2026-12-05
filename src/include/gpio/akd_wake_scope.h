#ifndef AKD_WAKE_SCOPE_H
#define AKD_WAKE_SCOPE_H

extern "C" {
#include "gpio/gpio.h"
}

/* Holds an AKD1500 wake reference for a scope, so every path out of it hands
 * the reference back. */
class AkdWakeScope {
   public:
    AkdWakeScope() {
        akd_wake_get();
    }
    ~AkdWakeScope() {
        akd_wake_put();
    }
    AkdWakeScope(const AkdWakeScope&) = delete;
    AkdWakeScope& operator=(const AkdWakeScope&) = delete;
};

#endif  // AKD_WAKE_SCOPE_H
