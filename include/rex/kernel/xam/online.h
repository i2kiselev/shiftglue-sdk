/**
 * @file        kernel/xam/online.h
 * @brief       What title-specific code needs from XAM's network play.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cstdint>

namespace rex::kernel::xam {

// The one title server the title-server list gives (nothing leaves the PC): connections to it go to
// xnet_title_services_port on this machine, where the title-specific stand-in answers.
inline constexpr uint8_t kTitleServer[4] = {10, 77, 254, 1};

// Network play was turned off: if it comes back on, the title's next save check must still see the profile's ID.
void ResetOnlineIdentity();
// Network play went on or off while the title runs: the title is told as a console tells it (LIVE link and
// connection changed, player 1 signed in again).
void NotifyOnlineChanged(bool online);

}  // namespace rex::kernel::xam
