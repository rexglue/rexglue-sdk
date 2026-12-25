// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/ui/shaders/dither_8bpc.xesli
// src/xenia/ui/shaders/noise.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

// Blue noise of 0 to 255 as an offset of (noise + 0.5) / 256 - 0.5 steps of 8 bits. The host rounds
// to the nearest step, and a color that is a step stays the same.
#define XE_NOISE(value) (value / 256.0f / 255.0f + (-0.5f + 0.5f / 256.0f) / 255.0f)
#define XE_NOISE_4(a, b, c, d) XE_NOISE(a), XE_NOISE(b), XE_NOISE(c), XE_NOISE(d)

#ifdef XESL_LANGUAGE_GLSL
const float xe_dither_noise[] = {
#else
static const float xe_dither_noise[] = {
#endif
    XE_NOISE_4(62, 185, 238, 26), XE_NOISE_4(211, 88, 197, 37),
    XE_NOISE_4(216, 161, 207, 23), XE_NOISE_4(166, 109, 200, 35),
    XE_NOISE_4(222, 92, 136, 49), XE_NOISE_4(156, 59, 168, 96),
    XE_NOISE_4(250, 56, 121, 93), XE_NOISE_4(221, 1, 82, 130),
    XE_NOISE_4(174, 42, 199, 108), XE_NOISE_4(242, 18, 224, 125),
    XE_NOISE_4(179, 8, 147, 192), XE_NOISE_4(51, 139, 235, 24),
    XE_NOISE_4(150, 249, 12, 71), XE_NOISE_4(186, 138, 67, 28),
    XE_NOISE_4(85, 212, 75, 32), XE_NOISE_4(245, 72, 183, 98),
    XE_NOISE_4(58, 118, 143, 220), XE_NOISE_4(89, 115, 232, 194),
    XE_NOISE_4(154, 114, 231, 170), XE_NOISE_4(123, 155, 20, 217),
    XE_NOISE_4(188, 84, 205, 33), XE_NOISE_4(165, 4, 177, 43),
    XE_NOISE_4(253, 19, 60, 95), XE_NOISE_4(6, 206, 106, 38),
    XE_NOISE_4(234, 7, 175, 68), XE_NOISE_4(246, 53, 103, 134),
    XE_NOISE_4(79, 204, 132, 225), XE_NOISE_4(191, 65, 254, 162),
    XE_NOISE_4(131, 46, 110, 228), XE_NOISE_4(127, 148, 215, 13),
    XE_NOISE_4(160, 50, 178, 40), XE_NOISE_4(145, 31, 119, 77),
    XE_NOISE_4(213, 153, 190, 97), XE_NOISE_4(27, 195, 83, 237),
    XE_NOISE_4(193, 100, 244, 112), XE_NOISE_4(87, 236, 182, 15),
    XE_NOISE_4(57, 243, 76, 11), XE_NOISE_4(172, 63, 41, 116),
    XE_NOISE_4(29, 149, 0, 171), XE_NOISE_4(22, 203, 157, 99),
    XE_NOISE_4(140, 30, 202, 133), XE_NOISE_4(251, 219, 164, 135),
    XE_NOISE_4(210, 90, 64, 214), XE_NOISE_4(142, 78, 39, 223),
    XE_NOISE_4(184, 104, 163, 54), XE_NOISE_4(111, 91, 9, 240),
    XE_NOISE_4(52, 176, 230, 120), XE_NOISE_4(48, 247, 129, 2),
    XE_NOISE_4(241, 81, 229, 16), XE_NOISE_4(208, 141, 196, 80),
    XE_NOISE_4(21, 107, 159, 10), XE_NOISE_4(189, 105, 173, 61),
    XE_NOISE_4(25, 126, 44, 180), XE_NOISE_4(69, 34, 167, 122),
    XE_NOISE_4(187, 255, 36, 86), XE_NOISE_4(226, 74, 209, 144),
    XE_NOISE_4(227, 201, 151, 102), XE_NOISE_4(252, 218, 55, 233),
    XE_NOISE_4(70, 137, 198, 124), XE_NOISE_4(146, 17, 45, 94),
    XE_NOISE_4(117, 5, 73, 169), XE_NOISE_4(128, 3, 113, 152),
    XE_NOISE_4(14, 101, 47, 239), XE_NOISE_4(66, 181, 248, 158)
};

float XeDitherOffset(uint2 pixel) {
  pixel &= 15u;
  return xe_dither_noise[pixel.y * 16u + pixel.x];
}
