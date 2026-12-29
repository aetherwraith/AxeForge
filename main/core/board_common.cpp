#include "core/board.h"
#include "core/board_config.h"
#include "core/gates.h"
#include "sdkconfig.h"

namespace board {

uint16_t clamp_mv(int mv)
{
    if (mv < CONFIG_AF_MIN_CORE_MV) mv = CONFIG_AF_MIN_CORE_MV;
    if (mv > gates::max_mv()) mv = gates::max_mv();  // stock limit, or the envelope when overclocked
    return (uint16_t) mv;
}

uint16_t clamp_freq(int mhz)
{
    if (mhz < AF_MIN_FREQ_MHZ) mhz = AF_MIN_FREQ_MHZ;
    if (mhz > gates::max_freq()) mhz = gates::max_freq();
    return (uint16_t) mhz;
}

} // namespace board
