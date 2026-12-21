/* host sdkconfig shim — selects the C61 ENGINE personality of
 * setup_channel.c (the §8.5 dance under test) with the feature on. */
#pragma once
#define CONFIG_CLOCK_ENGINE_BUILD 1
#define CONFIG_CLOCK_SETUP_CHANNEL 1
