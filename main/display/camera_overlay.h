#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct CameraOverlayFace {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    float score = 0.0f;
    int recognized_id = -1;
    float similarity = 0.0f;
    std::string label;
};

struct CameraOverlay {
    uint16_t frame_width = 0;
    uint16_t frame_height = 0;
    uint32_t frame_format = 0;
    std::vector<CameraOverlayFace> faces;
};
