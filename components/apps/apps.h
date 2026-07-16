#pragma once

// #include "music_player/MusicPlayer.hpp"
#include "sdkconfig.h"
#if CONFIG_EXAMPLE_ENABLE_SETTINGS_APP
#include "setting/Setting.hpp"
#endif
#if CONFIG_EXAMPLE_ENABLE_DEMO_APPS
#include "game_2048/Game_2048.hpp"
#include "calculator/Calculator.hpp"
#endif
#if CONFIG_EXAMPLE_ENABLE_CAMERA_APP
#include "camera/Camera.hpp"
#endif
// #include "video_player/VideoPlayer.hpp"
