#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string_view>

#include "mtl_app_profile.h"

namespace dxvk::overlay {

  enum Line : uint32_t {
    Fps = 1, Frametime = 2, Gpu = 4, Draws = 8, Cpu = 16, Switches = 32, Version = 64,
    Full = Fps | Frametime | Draws | Version
  };

  struct Config {
    uint32_t lines = 0, anchor = 0;
    int x = 0, y = 0;
    float scale = 1;
  };

  inline std::string_view trim(std::string_view s) {
    constexpr auto space = " \t\r\n\f\v";
    auto first = s.find_first_not_of(space);
    return first == s.npos ? std::string_view() : s.substr(first, s.find_last_not_of(space) - first + 1);
  }

  inline bool matches(std::string_view s, std::string_view name) {
    if (s.size() != name.size())
      return false;
    for (size_t i = 0; i < s.size(); ++i) {
      char c = s[i];
      if ((c >= 'A' && c <= 'Z' ? c + 32 : c) != name[i])
        return false;
    }
    return true;
  }

  template<typename Warn>
  Config parse(const char* list, const char* pos, const char* offset, const char* scale, Warn warn) {
    Config cfg;
    auto rest = trim(list ? list : "");
    if (rest.empty() || rest == "0")
      return cfg;
    constexpr const char* names[] = {"fps", "frametime", "gpu", "draws", "cpu", "switches", "version"};
    bool unknown = false;
    while (!rest.empty()) {
      size_t comma = rest.find(',');
      auto token = trim(rest.substr(0, comma));
      uint32_t flag = token == "1" || matches(token, "full") ? Full : 0u;
      for (unsigned i = 0; i < std::size(names); ++i)
        if (matches(token, names[i]))
          flag = 1u << i;
      unknown |= !flag && !token.empty();
      cfg.lines |= flag;
      if (comma == rest.npos)
        break;
      rest.remove_prefix(comma + 1);
    }
    if (unknown)
      warn("D9MT_OVERLAY: ignoring unknown line(s)");
    if (!cfg.lines)
      return cfg;

    if (pos) {
      constexpr const char* anchors[] = {"top-left", "top-center", "top-right", "center-left", "center",
        "center-right", "bottom-left", "bottom-center", "bottom-right", "topleft", "topcenter",
        "topright", "centerleft", "centered", "centerright", "bottomleft", "bottomcenter", "bottomright"};
      size_t i = 0;
      while (i < std::size(anchors) && !matches(trim(pos), anchors[i]))
        ++i;
      if (i == std::size(anchors))
        warn("D9MT_OVERLAY_POS: using top-left");
      cfg.anchor = i % 9;
    }
    if (offset) {
      char* end;
      long x = std::strtol(offset, &end, 10);
      auto tail = trim(end);
      if (offset != end && !tail.empty() && tail.front() == ',') {
        const char* second = tail.data() + 1;
        long y = std::strtol(second, &end, 10);
        if (second != end && trim(end).empty()) {
          cfg.x = int(std::clamp(x, -4096L, 4096L));
          cfg.y = int(std::clamp(y, -4096L, 4096L));
        } else {
          warn("D9MT_OVERLAY_OFFSET: using 0,0");
        }
      } else {
        warn("D9MT_OVERLAY_OFFSET: using 0,0");
      }
    }
    if (scale) {
      char* end;
      double s = std::strtod(scale, &end);
      if (end != scale && trim(end).empty() && std::isfinite(s))
        cfg.scale = float(std::clamp(s, 0.5, 4.0));
      else
        warn("D9MT_OVERLAY_SCALE: using 1");
    }
    return cfg;
  }

  struct Layout {
    float x, y, width, height, pixel;
  };

  inline Layout layout(Config cfg, unsigned cols, unsigned rows, float w, float h, float backing) {
    if (!cols || !rows || w <= 0 || h <= 0)
      return {};
    if (!(backing > 0 && backing <= 8))
      backing = 1;
    float width = cols * 6 + 5, height = rows * 9 + 4;
    float pixel = std::min({2 * cfg.scale * backing, w / width, h / height});
    width = std::min(w, width * pixel);
    height = std::min(h, height * pixel);
    float inset = 6 * pixel;
    auto origin = [backing, inset](float room, unsigned anchor, int offset) {
      float start = anchor == 0 ? inset : anchor == 1 ? room / 2 : room - inset;
      return std::clamp(std::round(start + offset * backing), 0.f, room);
    };
    return {origin(w - width, cfg.anchor % 3, cfg.x), origin(h - height, cfg.anchor / 3, cfg.y),
            width, height, pixel};
  }

  struct Intervals {
    std::array<double, 300> values = {};
    size_t count = 0, next = 0;
    uint64_t last = 0;

    double sample(uint64_t now) {
      bool valid = last && now > last && now - last <= 1000000000;
      double ms = valid ? double(now - last) / 1e6 : 0;
      if (valid) {
        values[next] = ms;
        next = (next + 1) % values.size();
        count = std::min(count + 1, values.size());
      } else {
        next = count = 0;
      }
      last = now;
      return ms;
    }

    double low() const {
      if (!count)
        return 0;
      auto sorted = values;
      size_t slow = (count + 99) / 100;
      std::partial_sort(sorted.begin(), sorted.begin() + slow, sorted.begin() + count, std::greater<double>());
      double sum = 0;
      for (size_t i = 0; i < slow; ++i)
        sum += sorted[i];
      return 1000 * slow / sum;
    }
  };

  struct Display {
    Config config;
    Intervals intervals;
    char switches[48] = {};
    struct Quad { float x, y, glyph, pad; };
    Quad quads[1 + 7 * 47] = {};
    unsigned count = 0;
    unsigned rows = 0, cols = 0;
    uint64_t refresh = 0, previousDraws = 0;
    double elapsed = 0;
    unsigned frames = 0;

    Display(Config cfg, const AppProfile& p) : config(cfg) {
      const char* name = p.id == AppProfileId::Swtor ? "SWTOR"
        : p.id == AppProfileId::Swg ? "SWG" : "GENERIC";
      std::snprintf(switches, sizeof(switches), "%s FLUSH %d PREFETCH %d LEAD %u",
        name, p.flushCap, p.psPrefetch, p.limitFrameLead);
    }

    void reset() {
      intervals.last = refresh = 0;
    }

    void update(uint64_t now, uint64_t draws, double cpu, double gpu, uint32_t build) {
      if (!config.lines)
        return;
      double ms = intervals.sample(now);
      bool valid = ms > 0;
      uint64_t delta = draws - previousDraws;
      previousDraws = draws;
      if (valid) {
        elapsed += ms;
        frames++;
        if (now < refresh)
          return;
      }
      rows = cols = 0;
      count = 1;
      auto line = [this](const char* format, auto... args) {
        char dst[48];
        std::snprintf(dst, sizeof(dst), format, args...);
        unsigned col = 0;
        for (; dst[col]; ++col) {
          char c = dst[col];
          if (c > ' ' && c <= 'Z')
            quads[count++] = {3.f + 6 * col, 3.f + 9 * rows, float(c), 0};
        }
        cols = std::max(cols, col);
        ++rows;
      };
      if (config.lines & Fps)
        line(valid ? "FPS %.1F" : "FPS N/A", valid ? 1000 * frames / elapsed : 0);
      if (config.lines & Frametime)
        line(valid ? "%.2F MS  1%% LOW %.1F" : "MS N/A  1%% LOW N/A", valid ? elapsed / frames : 0, intervals.low());
      if (config.lines & Gpu)
        line(valid && gpu > 0 ? "GPU %.2F MS" : "GPU N/A", gpu);
      if (config.lines & Draws)
        line(valid ? "DRAWS %llu" : "DRAWS N/A", (unsigned long long)delta);
      if (config.lines & Cpu)
        line("CPU PRESENT %.2F MS", cpu);
      if (config.lines & Switches)
        line("%s", switches);
      if (config.lines & Version)
        line("D9MT %08X", build);
      quads[0] = {6.f * cols + 5, 9.f * rows + 4, 0, 0};
      elapsed = frames = 0;
      refresh = now + 250000000;
    }
  };
}
