// SPDX-License-Identifier: Apache-2.0
#include "report.hpp"

#include "percentile.hpp"
#include "png.hpp"

#include <kagami/core/json.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <yyjson.h>

#include <algorithm>
#include <format>
#include <numeric>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::bench {
namespace {

[[nodiscard]] bool passes(std::size_t metric, float value, float limit) {
    return metric == static_cast<std::size_t>(Metric::Detail) ? value >= limit : value <= limit;
}

[[nodiscard]] std::string_view nameOf(renderer::QualityTier tier) {
    switch (tier) {
    case renderer::QualityTier::Low:
        return "low";
    case renderer::QualityTier::Medium:
        return "medium";
    case renderer::QualityTier::High:
        return "high";
    case renderer::QualityTier::Ultra:
        return "ultra";
    }
    return ""; // Unreachable: GCC warns without a return after an exhaustive switch.
}

[[nodiscard]] double fpsOf(const TestResult& test) {
    const double ms = std::accumulate(test.frameMs.begin(), test.frameMs.end(), 0.0);
    return ms > 0.0 ? 1000.0 * static_cast<double>(test.frameMs.size()) / ms : 0.0;
}

[[nodiscard]] std::vector<std::pair<std::string, double>> medianPasses(const TestResult& test) {
    std::vector<std::pair<std::string, double>> out;
    out.reserve(test.passMs.size());
    for (const auto& [name, times] : test.passMs) {
        out.emplace_back(name, app::percentile(times, 0.5));
    }
    std::ranges::sort(out, std::greater{}, [](const auto& p) { return p.second; });
    return out;
}

[[nodiscard]] std::string settingsOf(const Options& o) {
    return std::format("{}x{}, {}, {}", o.width, o.height, nameOf(o.quality),
                       o.scale == 0.0F ? std::format("dynamic resolution for {} fps", o.fps)
                                       : std::format("scale {}", o.scale));
}

[[nodiscard]] std::string escaped(std::string_view text) {
    std::string out;
    for (const char c : text) {
        switch (c) {
        case '<':
            out += "&lt;";
            break;
        case '&':
            out += "&amp;";
            break;
        default: // Any other character of the text.
            out += c;
        }
    }
    return out;
}

[[nodiscard]] Result<void> writeText(const std::filesystem::path& path, std::string_view text) {
    return platform::writeFileAtomic(path, std::as_bytes(std::span(text)));
}

[[nodiscard]] std::string jsonOf(const Options& options, const Plan& plan, const Results& results,
                                 const Score& score) {
    const json::MutDoc owned(yyjson_mut_doc_new(nullptr));
    yyjson_mut_doc* doc = owned.get();
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    const auto text = [doc](yyjson_mut_val* to, const char* key, std::string_view value) {
        yyjson_mut_obj_add_strncpy(doc, to, key, value.data(), value.size());
    };
    text(root, "plan", plan.title);
    text(root, "adapter", results.adapter);
    text(root, "driver", results.driver);
    yyjson_mut_val* settings = yyjson_mut_obj_add_obj(doc, root, "settings");
    yyjson_mut_obj_add_uint(doc, settings, "width", options.width);
    yyjson_mut_obj_add_uint(doc, settings, "height", options.height);
    text(settings, "quality", nameOf(options.quality));
    yyjson_mut_obj_add_real(doc, settings, "scale", options.scale);
    yyjson_mut_obj_add_real(doc, settings, "fps", options.fps);
    yyjson_mut_obj_add_uint(doc, settings, "reference_samples", options.samples);
    yyjson_mut_obj_add_real(doc, root, "performance_score", score.performance);
    yyjson_mut_obj_add_real(doc, root, "picture_score", score.picture);
    yyjson_mut_obj_add_uint(doc, root, "checks", score.checks);
    yyjson_mut_obj_add_uint(doc, root, "passed", score.passed);
    yyjson_mut_val* tests = yyjson_mut_obj_add_arr(doc, root, "tests");
    for (const TestResult& test : results.tests) {
        yyjson_mut_val* t = yyjson_mut_arr_add_obj(doc, tests);
        text(t, "name", test.name);
        yyjson_mut_obj_add_real(doc, t, "fps", fpsOf(test));
        yyjson_mut_obj_add_uint(doc, t, "frames", test.frameMs.size());
        for (const auto& [key, times, share] : {std::tuple{"frame_ms_p50", &test.frameMs, 0.5},
                                                {"frame_ms_p95", &test.frameMs, 0.95},
                                                {"gpu_ms_p50", &test.gpuMs, 0.5},
                                                {"gpu_ms_p95", &test.gpuMs, 0.95}}) {
            yyjson_mut_obj_add_real(doc, t, key, app::percentile(*times, share));
        }
        yyjson_mut_obj_add_real(doc, t, "least_scale", test.leastScale);
        yyjson_mut_obj_add_real(doc, t, "most_scale", test.mostScale);
        yyjson_mut_obj_add_uint(doc, t, "device_memory_bytes", test.memory);
        yyjson_mut_obj_add_uint(doc, t, "triangles", test.triangles);
        yyjson_mut_obj_add_uint(doc, t, "drawn_meshlets", test.meshlets);
        yyjson_mut_val* regions = yyjson_mut_obj_add_arr(doc, t, "regions");
        for (const RegionResult& region : test.regions) {
            yyjson_mut_val* r = yyjson_mut_arr_add_obj(doc, regions);
            text(r, "name", region.region.name);
            for (std::size_t m = 0; m < kMetricCount; ++m) {
                const char* name = kMetricNames.at(m).data(); // A literal: ends with a null.
                if (const auto value = region.values.at(m)) {
                    yyjson_mut_obj_add_real(doc, r, name, *value);
                }
            }
        }
        yyjson_mut_val* passMs = yyjson_mut_obj_add_obj(doc, t, "pass_ms_p50");
        for (const auto& [name, ms] : medianPasses(test)) {
            yyjson_mut_obj_add(passMs, yyjson_mut_strncpy(doc, name.data(), name.size()),
                               yyjson_mut_real(doc, ms));
        }
    }
    return json::write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES);
}

/// The frame times as a curve, from 0 to twice their median.
[[nodiscard]] std::string curve(const std::vector<double>& ms) {
    constexpr double kWidth = 600.0;
    constexpr double kHeight = 60.0;
    const double top = 2.0 * app::percentile(ms, 0.5);
    std::string points;
    for (std::size_t i = 0; i < ms.size(); ++i) {
        points += std::format("{:.1f},{:.1f} ",
                              kWidth * static_cast<double>(i) / static_cast<double>(ms.size()),
                              kHeight * (1.0 - std::min(ms[i] / top, 1.0)));
    }
    return std::format("<svg viewBox='0 0 {0} {1}' width='{0}' height='{1}'><line x1='0' x2='{0}' "
                       "y1='{2}' y2='{2}'/><polyline points='{3}'/></svg>",
                       kWidth, kHeight, kHeight / 2, points);
}

constexpr std::string_view kStyle =
    "<style>body{font:15px/1.5 system-ui,sans-serif;background:#16181b;color:#dde1e5;max-width:"
    "1500px;margin:2em auto;padding:0 1em}h1,h2{font-weight:600}h2{margin-top:2.5em;border-top:1px "
    "solid #3a3f45;padding-top:1em}table{border-collapse:collapse;margin:1em 0}td,th{padding:.25em "
    ".9em;text-align:right;border-bottom:1px solid "
    "#2c3035}td:first-child,th:first-child{text-align:"
    "left}.good{color:#7ccf8a}.bad{color:#ff8a7a}.dim{color:#8b949e}img{max-width:100%;display:"
    "block}.wide{display:flex;gap:8px}.wide figure{flex:1;margin:0}figure{margin:1em 0}figcaption{"
    "color:#8b949e}svg{background:#1e2125}polyline{fill:none;stroke:#6cb1ff}line{stroke:#3a3f45}"
    ".score{font-size:2.2em;font-weight:600;margin-right:1.5em}a{color:#6cb1ff}</style>";

/// A value with its limit, if it has one.
[[nodiscard]] std::string cellOf(const RegionResult& region, std::size_t metric) {
    const auto value = region.values.at(metric);
    const auto limit = region.region.limits.at(metric);
    if (!value) {
        return "<td class=dim>–";
    }
    if (!limit) {
        return std::format("<td class=dim>{:.2f}", *value);
    }
    const bool atLeast = metric == static_cast<std::size_t>(Metric::Detail);
    return std::format("<td class={}>{:.2f} <small class=dim>{}{:.4g}</small>",
                       passes(metric, *value, *limit) ? "good" : "bad", *value, atLeast ? "≥" : "≤",
                       *limit);
}

[[nodiscard]] std::string regionsOf(const TestResult& test) {
    std::string out = "<table><tr><th>Region";
    for (const std::string_view name : kMetricNames) {
        out += std::format("<th>{}", name);
    }
    for (const RegionResult& region : test.regions) {
        out += std::format("<tr><td>{}", escaped(region.region.name));
        for (std::size_t m = 0; m < kMetricCount; ++m) {
            out += cellOf(region, m);
        }
    }
    return out + "</table>";
}

[[nodiscard]] std::string picturesOf(const TestResult& test) {
    std::string out = "<div class=wide>";
    const bool reference = !test.reference.pixels.empty();
    for (const auto& [file, caption] : {std::pair{"image", "Last frame"},
                                        {"reference", "Path-traced reference"},
                                        {"change", "Change of blocks over the frames"}}) {
        if (reference || std::string_view(file) != "reference") {
            out += std::format("<figure><a href='{0}_{1}.png'><img loading=lazy "
                               "src='{0}_{1}.png'></a><figcaption>{2}</figcaption></figure>",
                               test.name, file, caption);
        }
    }
    out += "</div>";
    for (std::size_t i = 0; i < test.regions.size(); ++i) {
        out += std::format("<figure><img loading=lazy src='{}_{}.png'><figcaption>{}: {}first, "
                           "middle and last frame, full size</figcaption></figure>",
                           test.name, i, escaped(test.regions[i].region.name),
                           reference ? "reference, " : "");
    }
    return out;
}

[[nodiscard]] std::string testOf(const TestResult& test) {
    std::string out = std::format("<h2 id='{}'>{}</h2><p>{}<p>{}", test.name, escaped(test.title),
                                  escaped(test.shows), curve(test.frameMs));
    out += std::format("<p class=dim>{:.2f} GiB of device memory, {:.1f} million triangles, {} "
                       "meshlets drawn<details><summary>Passes, median</summary><table>",
                       static_cast<double>(test.memory) / (1024.0 * 1024.0 * 1024.0),
                       test.triangles * 1e-6, test.meshlets);
    for (const auto& [name, ms] : medianPasses(test)) {
        out += std::format("<tr><td>{}<td>{:.2f} ms", name, ms);
    }
    return out + "</table></details>" + regionsOf(test) + picturesOf(test);
}

[[nodiscard]] std::string htmlOf(const Options& options, const Plan& plan, const Results& results,
                                 const Score& score) {
    std::string out = std::format(
        "<!doctype html><meta charset=utf-8><title>{0}</title>{1}<h1>{0}</h1><p>{2} ({3})<br>{4}"
        "<p><span class=score>{5:.0f} <small class=dim>performance</small></span><span "
        "class=score>{6:.0f} <small class=dim>picture, of 100</small></span>{7} of {8} checks pass",
        escaped(plan.title), kStyle, escaped(results.adapter), escaped(results.driver),
        settingsOf(options), score.performance, score.picture, score.passed, score.checks);
    out += "<table><tr><th>Test<th>fps<th>frame p50<th>frame p95<th>GPU p50<th>scale<th>checks";
    for (const TestResult& test : results.tests) {
        const Score own = scoreOf({.adapter = {}, .driver = {}, .tests = {test}});
        out += std::format("<tr><td><a href='#{}'>{}</a><td>{:.1f}<td>{:.1f} ms<td>{:.1f} ms<td>"
                           "{:.1f} ms<td>{:.2f}–{:.2f}<td class={}>{}/{}",
                           test.name, escaped(test.title), fpsOf(test),
                           app::percentile(test.frameMs, 0.5), app::percentile(test.frameMs, 0.95),
                           app::percentile(test.gpuMs, 0.5), test.leastScale, test.mostScale,
                           own.passed == own.checks ? "good" : "bad", own.passed, own.checks);
    }
    out += "</table>";
    for (const TestResult& test : results.tests) {
        out += testOf(test);
    }
    return out;
}

[[nodiscard]] Result<void> writePictures(const std::filesystem::path& out, const TestResult& test) {
    const auto write = [&](std::string_view name, const Picture& picture) -> Result<void> {
        if (picture.pixels.empty()) {
            return {};
        }
        return app::writePng(out / std::format("{}_{}.png", test.name, name), picture.width,
                             picture.height, picture.pixels);
    };
    auto done = write("image", test.image)
                    .and_then([&] { return write("reference", test.reference); })
                    .and_then([&] { return write("change", test.change); });
    for (std::size_t i = 0; done && i < test.regions.size(); ++i) {
        done = write(std::to_string(i), test.regions[i].strip);
    }
    return done;
}

} // namespace

Score scoreOf(const Results& results) {
    Score score;
    double ms = 0.0;
    std::size_t frames = 0;
    double closeness = 0.0;
    for (const TestResult& test : results.tests) {
        ms += std::accumulate(test.frameMs.begin(), test.frameMs.end(), 0.0);
        frames += test.frameMs.size();
        for (const RegionResult& region : test.regions) {
            for (std::size_t m = 0; m < kMetricCount; ++m) {
                const auto value = region.values.at(m);
                const auto limit = region.region.limits.at(m);
                if (!value || !limit) {
                    continue;
                }
                const bool good = passes(m, *value, *limit);
                ++score.checks;
                score.passed += good ? 1 : 0;
                const float share = m == static_cast<std::size_t>(Metric::Detail) ? *value / *limit
                                                                                  : *limit / *value;
                closeness += good ? 1.0 : std::max(share, 0.0F);
            }
        }
    }
    score.performance = ms > 0.0 ? 1e5 * static_cast<double>(frames) / ms : 0.0;
    score.picture = score.checks > 0 ? 100.0 * closeness / score.checks : 0.0;
    return score;
}

Result<void> writeReport(const Options& options, const Plan& plan, const Results& results) {
    const Score score = scoreOf(results);
    for (const TestResult& test : results.tests) {
        logInfo("{:<12} {:6.1f} fps, frame p50 {:6.2f} ms p95 {:6.2f} ms, scale {:.2f}-{:.2f}",
                test.name, fpsOf(test), app::percentile(test.frameMs, 0.5),
                app::percentile(test.frameMs, 0.95), test.leastScale, test.mostScale);
        for (const RegionResult& region : test.regions) {
            std::string line;
            for (std::size_t m = 0; m < kMetricCount; ++m) {
                if (const auto value = region.values.at(m)) {
                    const auto limit = region.region.limits.at(m);
                    line += std::format(" {} {:.2f}{}", kMetricNames.at(m), *value,
                                        limit && !passes(m, *value, *limit) ? "!" : "");
                }
            }
            logInfo("  {:<16}{}", region.region.name, line);
        }
        if (auto written = writePictures(options.out, test); !written) {
            return written;
        }
    }
    logInfo("performance {:.0f}, picture {:.0f} of 100, {} of {} checks pass ({})",
            score.performance, score.picture, score.passed, score.checks, settingsOf(options));
    return writeText(options.out / "results.json", jsonOf(options, plan, results, score))
        .and_then([&] {
            return writeText(options.out / "index.html", htmlOf(options, plan, results, score));
        });
}

} // namespace kagami::bench
