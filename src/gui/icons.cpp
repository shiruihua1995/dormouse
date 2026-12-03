// 鍥炬爣搴撳疄鐜帮細path 甯搁噺 + M/L/H/V/A/Z 瀛愰泦瑙ｆ瀽鍣紙Rust icons.rs 绉绘锛夈€?
#include "gui/icons.h"

#include <algorithm>
#include <cmath>

namespace gui {
namespace icons {

const char* HOME =
    "M17.49 8.63L10.81 2.67A1.22 1.22 0 0 0 9.19 2.67L2.51 8.63L2.38 8.79L2.31 8.97L2.29 9.16"
    "L2.34 9.35L2.43 9.51L2.56 9.65L2.74 9.73L2.95 9.77H3.8V16.69A0.95 0.95 0 0 0 4.75 17.64H"
    "15.25A0.95 0.95 0 0 0 16.2 16.69V9.77H17.05L17.26 9.73L17.44 9.64L17.57 9.51L17.66 9.35L"
    "17.71 9.16L17.69 8.97L17.62 8.79L17.49 8.63Z";
const char* PLANS =
    "M16.63 8.19H2.87M16.63 6.71V16.47A1.67 1.67 0 0 1 14.96 18.13H4.54A1.67 1.67 0 0 1 2.87 "
    "16.47V6.05A1.67 1.67 0 0 1 4.54 4.38H10.77";
const char* WAKE =
    "M2.91 10.35A7.13 7.13 0 1 1 17.17 10.35A7.13 7.13 0 1 1 2.91 10.35ZM9.54 10.35A0.5 0.5 0"
    " 1 1 10.54 10.35A0.5 0.5 0 1 1 9.54 10.35ZM10.04 5.12V9.67M10.73 10.35H13.99M5.37 15.73L"
    "4.88 17.78M14.72 15.73L15.21 17.78";
const char* POWER =
    "M10 3.5V8.25M12.19 4.94A5.51 5.51 0 0 1 15.51 10L15.48 10.56L15.4 11.11L15.26 11.64L15.0"
    "8 12.14L14.84 12.63L14.57 13.08L14.25 13.5L13.9 13.9L13.5 14.25L13.08 14.57L12.63 14.84L"
    "12.14 15.08L11.64 15.26L11.11 15.4L10.56 15.48L10 15.51L9.44 15.48L8.89 15.4L8.36 15.26L"
    "7.86 15.08L7.37 14.84L6.92 14.57L6.5 14.25L6.1 13.9L5.75 13.5L5.43 13.08L5.16 12.63L4.92"
    " 12.14L4.74 11.64L4.6 11.11L4.52 10.56L4.49 10L4.55 9.19L4.73 8.41L5.01 7.67L5.39 6.98L5"
    ".87 6.35L6.44 5.79L7.09 5.32L7.81 4.94M18.96 10L18.91 10.92L18.78 11.81L18.56 12.66L18.2"
    "5 13.49L17.88 14.27L17.43 15.01L16.91 15.7L16.33 16.33L15.7 16.91L15.01 17.43L14.27 17.8"
    "8L13.49 18.25L12.66 18.56L11.81 18.78L10.92 18.91L10 18.96L9.08 18.91L8.19 18.78L7.34 18"
    ".56L6.51 18.25L5.73 17.88L4.99 17.43L4.3 16.91L3.67 16.33L3.09 15.7L2.57 15.01L2.12 14.2"
    "7L1.75 13.49L1.44 12.66L1.22 11.81L1.09 10.92L1.04 10L1.09 9.08L1.22 8.19L1.44 7.34L1.75"
    " 6.51L2.12 5.73L2.57 4.99L3.09 4.3L3.67 3.67L4.3 3.09L4.99 2.57L5.73 2.12L6.51 1.75L7.34"
    " 1.44L8.19 1.22L9.08 1.09L10 1.04L10.92 1.09L11.81 1.22L12.66 1.44L13.49 1.75L14.27 2.12"
    "L15.01 2.57L15.7 3.09L16.33 3.67L16.91 4.3L17.43 4.99L17.88 5.73L18.25 6.51L18.56 7.34L1"
    "8.78 8.19L18.91 9.08L18.96 10";
const char* MOON =
    "M14.27 17.13L15.1 16.52L15.85 15.81L16.51 15.01L17.07 14.14L17.52 13.2L17.85 12.2L18.05 "
    "11.14L18.13 10.05L18.05 8.93L17.84 7.85L17.49 6.83L17.02 5.87L16.43 4.99L15.75 4.19L14.9"
    "7 3.48L14.1 2.87A8.39 8.39 0 0 1 15.36 7.28L15.32 8.15L15.19 8.98L14.98 9.79L14.7 10.57L"
    "14.34 11.31L13.92 12L13.43 12.65L12.89 13.25L12.29 13.8L11.64 14.28L10.94 14.7L10.21 15."
    "06L9.43 15.34L8.62 15.55L7.79 15.68L6.92 15.72A8.39 8.39 0 0 1 2.5 14.46A8.5 8.5 0 0 0 5"
    ".11 17.13";
const char* SUN =
    "M10 3L11.74 5.8L14.95 5.05L14.2 8.26L17 10L14.2 11.74L14.95 14.95L11.74 14.2L10 17L8.26 "
    "14.2L5.05 14.95L5.8 11.74L3 10L5.8 8.26L5.05 5.05L8.26 5.8ZM8.94 7.44A2.77 2.77 0 1 1 11"
    ".06 12.56A2.77 2.77 0 0 1 8.94 7.44";
const char* PLUS =
    "M10 2.92V17.08M17.08 10H2.92";
const char* CLOSE =
    "M1.25 18.75L18.75 1.25M18.75 18.75L1.25 1.25";
const char* CHECK =
    "M16.27 2.29L15.11 3.7L14.07 5.05L13.15 6.33L12.33 7.54L11.61 8.69L10.98 9.75L10.45 10.74"
    "L9.99 11.64L9.61 12.45L9.3 13.16L9.06 13.78L8.87 14.3L8.74 14.7L8.65 15L8.6 15.18L8.59 1"
    "5.24L8.54 15.11L8.47 14.96L8.39 14.76L8.15 14.25L7.85 13.62L7.09 12.26L6.67 11.64L6.23 1"
    "1.12";
const char* INFO =
    "M10 1.72A8.28 8.28 0 1 1 1.72 10A8.29 8.29 0 0 1 10 1.72M10 17.44A7.44 7.44 0 1 0 2.56 1"
    "0A7.45 7.45 0 0 0 10 17.44M9.58 12.5A0.42 0.42 0 0 0 10.42 12.5V9.15A0.42 0.42 0 0 0 9.5"
    "8 9.15ZM9.5 7.5A0.5 0.5 0 1 1 10.5 7.5A0.5 0.5 0 1 1 9.5 7.5Z";
const char* WARNING =
    "M18.36 14.77L11.53 2.91A1.78 1.78 0 0 0 8.47 2.91L1.64 14.77A1.68 1.68 0 0 0 1.64 16.47A"
    "1.75 1.75 0 0 0 3.17 17.34H16.83A1.75 1.75 0 0 0 18.36 16.47A1.68 1.68 0 0 0 18.36 14.77"
    "M17.55 16A0.82 0.82 0 0 1 16.83 16.41H3.17A0.82 0.82 0 0 1 2.45 16A0.74 0.74 0 0 1 2.45 "
    "15.24L9.28 3.38A0.84 0.84 0 0 1 10.72 3.38L17.55 15.24A0.74 0.74 0 0 1 17.55 16M9.53 11."
    "25V8.13A0.47 0.47 0 0 1 10.47 8.13V11.25A0.47 0.47 0 0 1 9.53 11.25M10.78 14.06A0.78 0.7"
    "8 0 1 1 10 13.28A0.78 0.78 0 0 1 10.78 14.06";
const char* ICON_ERROR =
    "M10 2A8 8 0 1 1 10 18A8 8 0 0 1 10 2M10 12.5A0.75 0.75 0 1 0 10 14A0.75 0.75 0 0 0 10 12"
    ".5M10 6A0.5 0.5 0 0 0 9.51 6.41L9.5 6.5V11L9.51 11.09A0.5 0.5 0 0 0 10.49 11.09L10.5 11V"
    "6.5L10.49 6.41A0.5 0.5 0 0 0 10 6";
const char* CLOCK =
    "M10 1.25L9.11 1.3L8.24 1.43L7.4 1.64L6.6 1.94L5.83 2.31L5.11 2.75L4.44 3.25L3.82 3.82L3."
    "25 4.44L2.75 5.11L2.31 5.83L1.94 6.6L1.64 7.4L1.43 8.24L1.3 9.11L1.25 10L1.3 10.89L1.43 "
    "11.76L1.64 12.6L1.94 13.4L2.31 14.17L2.75 14.89L3.25 15.56L3.82 16.18L4.44 16.75L5.11 17"
    ".25L5.83 17.69L6.6 18.06L7.4 18.36L8.24 18.57L9.11 18.7L10 18.75L10.89 18.7L11.76 18.57L"
    "12.6 18.36L13.4 18.06L14.17 17.69L14.89 17.25L15.56 16.75L16.18 16.18L16.75 15.56L17.25 "
    "14.89L17.69 14.17L18.06 13.4L18.36 12.6L18.57 11.76L18.7 10.89L18.75 10L18.7 9.11L18.57 "
    "8.24L18.36 7.4L18.06 6.6L17.69 5.83L17.25 5.11L16.75 4.44L16.18 3.82L15.56 3.25L14.89 2."
    "75L14.17 2.31L13.4 1.94L12.6 1.64L11.76 1.43L10.89 1.3L10 1.25M10 18.13L9.17 18.08L8.36 "
    "17.96L7.59 17.76L6.84 17.49L6.13 17.14L5.46 16.74L4.26 15.74L3.26 14.54L2.86 13.87L2.51 "
    "13.16L2.24 12.41L2.04 11.64L1.92 10.83L1.88 10L1.92 9.17L2.04 8.36L2.24 7.59L2.51 6.84L2"
    ".86 6.13L3.26 5.46L4.26 4.26L5.46 3.26L6.13 2.86L6.84 2.51L7.59 2.24L8.36 2.04L9.17 1.92"
    "L10 1.88L10.83 1.92L11.64 2.04L12.41 2.24L13.16 2.51L13.87 2.86L14.54 3.26L15.74 4.26L16"
    ".74 5.46L17.14 6.13L17.49 6.84L17.76 7.59L17.96 8.36L18.08 9.17L18.13 10L18.08 10.83L17."
    "96 11.64L17.76 12.41L17.49 13.16L17.14 13.87L16.74 14.54L15.74 15.74L14.54 16.74L13.87 1"
    "7.14L13.16 17.49L12.41 17.76L11.64 17.96L10.83 18.08L10 18.13M5.31 0L4.37 0.1L3.49 0.37L"
    "2.69 0.8L2 1.37L1.43 2.07L0.99 2.86L0.72 3.74L0.63 4.69V5.35A0.31 0.31 0 0 0 1.25 5.35V4"
    ".69L1.33 3.87L1.57 3.11L1.94 2.42L2.44 1.82L3.04 1.32L3.73 0.94L4.49 0.71L5.31 0.63H5.86"
    "A0.31 0.31 0 0 0 5.86 0ZM14.61 0H14.06A0.31 0.31 0 0 0 14.06 0.63H14.61L15.43 0.71L16.19"
    " 0.94L16.88 1.32L17.48 1.82L17.98 2.42L18.35 3.11L18.59 3.87L18.67 4.69V5.35A0.31 0.31 0"
    " 0 0 19.3 5.35V4.69L19.2 3.74L18.93 2.86L18.5 2.07L17.92 1.37L17.23 0.8L16.43 0.37L15.55"
    " 0.1L14.61 0M10 10.18V5.82A0.31 0.31 0 0 0 9.38 5.82V10.31L9.47 10.53L12.54 13.61A0.31 0"
    ".31 0 0 0 12.98 13.61A0.31 0.31 0 0 0 12.98 13.16ZM1.81 19.88L3.69 17.38A0.31 0.31 0 0 0"
    " 3.19 17L1.31 19.5A0.31 0.31 0 0 0 1.81 19.88M16.81 17A0.31 0.31 0 0 0 16.31 17.37L18.19"
    " 19.87A0.31 0.31 0 0 0 18.69 19.5Z";
const char* SNOOZE =
    "M9.68 14.93V16.4M4.98 10.02H3.51M9.77 17.76A7.68 7.68 0 0 1 9.77 2.39M9.68 3.62V5.09M17."
    "92 17.81L15.31 11.72L13.63 7.21L11.8 7.94L9.7 10.41L11.9 11.16M15.31 11.72L13.33 12.45";
const char* MENU =
    "M2.29 10H17.71M2.29 15.42H17.71M2.29 4.58H17.71";
const char* CHEVRON =
    "M9.08 13.88L8.52 13.32L11.84 10L8.52 6.68L9.08 6.12L12.96 10Z";
const char* DOWN =
    "M10 12.96L6.12 9.08L6.68 8.52L10 11.84L13.32 8.52L13.88 9.08Z";
const char* COPY =
    "M6.67 5.42H11.67A1.25 1.25 0 0 1 12.92 6.67V15A1.25 1.25 0 0 1 11.67 16.25H6.67A1.25 1.2"
    "5 0 0 1 5.42 15V6.67A1.25 1.25 0 0 1 6.67 5.42ZM7.08 5A1.25 1.25 0 0 1 8.33 3.75H13.33A1"
    ".25 1.25 0 0 1 14.58 5V13.33A1.25 1.25 0 0 1 13.33 14.58";
const char* SHIELD =
    "M10 18.13L11.36 17.56L12.6 16.84L13.72 15.99L14.69 15L15.51 13.89L15.85 13.3L16.15 12.68"
    "L16.41 12.03L16.61 11.36L16.77 10.67L16.88 9.96A33.08 33.08 0 0 0 16.85 4.95A1.06 1.06 0"
    " 0 0 15.82 3.97L14.5 3.87L13.82 3.76L13.14 3.59L12.47 3.35L11.82 3.04L11.19 2.63L10.6 2."
    "12A0.85 0.85 0 0 0 9.4 2.12L8.81 2.63L8.18 3.04L7.53 3.35L6.86 3.59L6.18 3.76L5.5 3.87L4"
    ".18 3.97A1.06 1.06 0 0 0 3.16 4.95A33.08 33.08 0 0 0 3.13 9.96L3.23 10.67L3.39 11.36L3.5"
    "9 12.03L3.85 12.68L4.15 13.3L4.49 13.89L5.31 15L6.28 15.99L7.4 16.84L8.64 17.56L10 18.13";
const char* TRASH =
    "M5.5 5.76L7 16.67H13L14.5 5.76M5 5.56H15M12.14 5.83V5A1.67 1.67 0 0 0 10.48 3.33H9.53A1."
    "67 1.67 0 0 0 7.86 5V5.83M9.98 8.79V13.64M8 8.79L8.5 13.64M12 8.79L11.5 13.64";
const char* TIMER =
    "M11.41 2.19L14.12 4.89L13.63 7.21M11.8 7.94L13.33 12.45L11.41 13.78L11.15 17.81M17.92 17"
    ".81L15.31 11.72L13.63 7.21L11.8 7.94L9.7 10.41L11.9 11.16M15.31 11.72L13.33 12.45";
// Volume: speaker body (trapezoid) + two right-bulging wave arcs, in the 20x20 viewBox.
// Authored with M/L/H/V/A/Z only on purpose: the parser below has no C/S/Q support
// (lucide's original volume-2 path uses a/c and would be silently dropped).
const char* VOLUME =
    "M8.6 3.9L4.6 7.4H1.9V12.6H4.6L8.6 16.1ZM12.2 7.4A3.6 3.6 0 0 1 12.2 12.6"
    "M14.9 4.6A7.3 7.3 0 0 1 14.9 15.4";

// Metrics: activity waveform (ECG-like polyline), 20x20 viewBox.
// Same constraint as VOLUME above: M/L only, no C/S/Q (the parser would drop them
// and leave a broken icon).
const char* METRICS = "M2 11H5L7 6L9 15L11 9L13 11H18";

// 截图：四角框 + 中心十字（20x20 viewBox）。
// 同样只用 M/L/H/V：lucide 的 scan / crop 原版带弧线，本工程的解析器会把它们丢掉。
const char* SCREENSHOT =
    "M3 7V4H6.5M13.5 4H17V7M17 13V16H13.5M6.5 16H3V13M6.5 10H13.5M10 6.5V13.5";

// 设置（齿轮）不是一段 path：外圈是 8 段虚线圆，而 path 子集没有 dash 指令，
// 写成实线圆会丢掉设计意图（design/desktop-ui-v3/prototype.html 的 i-settings）。
// 这里只保留哨兵字符串，真正的几何绘制在 widgets.cpp 的 draw_icon 里特判。
const char* SETTINGS_SPECIAL = "\x01" "gear";

namespace {

using Pt = std::pair<float, float>;

bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ','; }

void skip_ws(const std::string& b, size_t& i) {
  while (i < b.size() && is_ws(b[i])) ++i;
}

// 璇诲彇涓€涓暟锛涜礋鍙峰彧鍦ㄦ暟瀛楀紑澶存垚绔嬶紙"1-5" -> 1 涓?-5锛夈€?
bool read_num(const std::string& b, size_t& i, float& out) {
  skip_ws(b, i);
  size_t s = i;
  while (i < b.size()) {
    char c = b[i];
    if (c >= '0' && c <= '9') {
      ++i;
    } else if (c == '.') {
      ++i;
    } else if ((c == '-' || c == '+') && i == s) {
      ++i;
    } else {
      break;
    }
  }
  if (i == s) return false;
  try {
    out = std::stof(b.substr(s, i - s));
    return true;
  } catch (...) {
    return false;
  }
}

bool read_flag(const std::string& b, size_t& i) {
  float v = 0;
  return read_num(b, i, v) && std::fabs(v) > 0.5f;
}

// SVG 绔偣寮忓渾寮?-> 閲囨牱鎶樼嚎锛?掳 涓€妗ｏ級銆?
std::vector<Pt> arc_points(Pt from, float rx, float ry, bool large, bool sweep, Pt to) {
  std::vector<Pt> out;
  if (from == to || rx <= 0 || ry <= 0) return out;
  float dx2 = (from.first - to.first) / 2.0f;
  float dy2 = (from.second - to.second) / 2.0f;
  rx = std::fabs(rx);
  ry = std::fabs(ry);
  float lambda = (dx2 * dx2) / (rx * rx) + (dy2 * dy2) / (ry * ry);
  if (lambda > 1.0f) {
    float k = std::sqrt(lambda);
    rx *= k;
    ry *= k;
  }
  float sign = (large != sweep) ? 1.0f : -1.0f;
  float num = rx * rx * ry * ry - rx * rx * dy2 * dy2 - ry * ry * dx2 * dx2;
  float den = rx * rx * dy2 * dy2 + ry * ry * dx2 * dx2;
  float co = sign * (den <= 0 ? 0.0f : std::sqrt(std::max(0.0f, num / den)));
  float cxp = co * (rx * dy2 / ry);
  float cyp = co * (-ry * dx2 / rx);
  float cx = cxp + (from.first + to.first) / 2.0f;
  float cy = cyp + (from.second + to.second) / 2.0f;

  // 角度基准必须是真正的圆心 (cx, cy)。用中心偏移量 (cxp, cyp) 是错的：
  // atan2(ay + k, ax + k) 并不是 atan2(ay, ax) 的常数旋转，两者只在 k = 0 时相等。
  // 弦恰好等于直径时（co == 0）误差最大 —— 半圆会被画成整圆（SNOOZE），
  // 弦接近直径的月亮会丢掉小半边（MOON）。对照渲染见 docs。
  float t0 = std::atan2((from.second - cy) / ry, (from.first - cx) / rx);
  float t1 = std::atan2((to.second - cy) / ry, (to.first - cx) / rx);
  float delta = t1 - t0;
  const float TAU = 6.28318530718f;
  if (!sweep && delta > 0) delta -= TAU;
  if (sweep && delta < 0) delta += TAU;

  float stepsf = std::ceil(std::fabs(delta) / 3.14159265f * 36.0f);
  int steps = static_cast<int>(stepsf);
  if (steps < 2) steps = 2;
  if (steps > 180) steps = 180;
  for (int k = 1; k <= steps; ++k) {
    float t = t0 + delta * (static_cast<float>(k) / steps);
    out.push_back({cx + rx * std::cos(t), cy + ry * std::sin(t)});
  }
  return out;
}

void flush(std::vector<std::vector<Pt>>& out, std::vector<Pt>& poly) {
  if (poly.size() > 1) {
    out.push_back(poly);
    poly.clear();
  } else {
    poly.clear();
  }
}

}  // namespace

std::vector<std::vector<Pt>> parse(const std::string& d) {
  std::vector<std::vector<Pt>> out;
  std::vector<Pt> poly;
  // 显式 float 字面量：{0, 0} 会走 std::pair 的 int->float 转换构造，在 /W4 下
  // 从 MSVC 的 <utility> 里带出 C4244 模板噪声。
  Pt cur{0.0f, 0.0f};
  Pt start{0.0f, 0.0f};
  char cmd = 'M';
  size_t i = 0;

  while (i < d.size()) {
    skip_ws(d, i);
    if (i >= d.size()) break;
    char c = d[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
      cmd = c;
      ++i;
    }
    float x = 0, y = 0, rx = 0, ry = 0;
    bool ok = true;
    switch (cmd) {
      case 'M':
      case 'm':
        ok = read_num(d, i, x) && read_num(d, i, y);
        if (!ok) break;
        if (cmd == 'm') {
          cur = {cur.first + x, cur.second + y};
        } else {
          cur = {x, y};
        }
        start = cur;
        flush(out, poly);
        poly.push_back(cur);
        cmd = (cmd == 'M') ? 'L' : 'l';
        break;
      case 'L':
      case 'l':
        ok = read_num(d, i, x) && read_num(d, i, y);
        if (!ok) break;
        if (cmd == 'l') {
          cur = {cur.first + x, cur.second + y};
        } else {
          cur = {x, y};
        }
        poly.push_back(cur);
        break;
      case 'H':
      case 'h':
        ok = read_num(d, i, x);
        if (!ok) break;
        cur.first = (cmd == 'h') ? cur.first + x : x;
        poly.push_back(cur);
        break;
      case 'V':
      case 'v':
        ok = read_num(d, i, y);
        if (!ok) break;
        cur.second = (cmd == 'v') ? cur.second + y : y;
        poly.push_back(cur);
        break;
      case 'A':
      case 'a': {
        ok = read_num(d, i, rx) && read_num(d, i, ry);
        if (!ok) break;
        float rot = 0;
        read_num(d, i, rot);  // 鏃嬭浆瑙掞紙鍥炬爣鏃犳き鍦嗘棆杞紝蹇界暐锛?
        bool large = read_flag(d, i);
        bool sweep = read_flag(d, i);
        ok = read_num(d, i, x) && read_num(d, i, y);
        if (!ok) break;
        Pt to = (cmd == 'a') ? Pt{cur.first + x, cur.second + y} : Pt{x, y};
        auto pts = arc_points(cur, rx, ry, large, sweep, to);
        poly.insert(poly.end(), pts.begin(), pts.end());
        cur = to;
        break;
      }
      case 'Z':
      case 'z':
        poly.push_back(start);
        cur = start;
        flush(out, poly);
        break;
      default:
        // 鏈煡鍛戒护锛氬悶涓€涓暟闃叉寰幆
        float dummy = 0;
        if (!read_num(d, i, dummy)) {
          i = d.size();  // 鏃犲彲鍚炴暟鎹紝缁堟
        }
        break;
    }
    if (!ok) break;
  }
  flush(out, poly);
  return out;
}

}  // namespace icons
}  // namespace gui
