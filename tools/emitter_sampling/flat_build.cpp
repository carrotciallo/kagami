// SPDX-License-Identifier: Apache-2.0
// Full bounded CPU baseline with precomputed cooked object-space area vectors.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <vector>
struct Vec {
    float x, y, z;
};
struct Entry {
    float threshold;
    std::uint32_t alias;
    float pdf;
};
struct Triangle {
    std::uint32_t instance, primitive;
};
int main() {
    constexpr std::uint32_t m = 150152, n = m * 400;
    std::vector<Vec> normals(m);
    std::ifstream input("bench-normals.bin", std::ios::binary);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): read packed POD float triples.
    if (!input.read(reinterpret_cast<char*>(normals.data()), m * sizeof(Vec)))
        return 1;
    const auto start = std::chrono::steady_clock::now();
    std::vector<float> w;
    w.reserve(n);
    std::vector<Triangle> triangles;
    triangles.reserve(n);
    double total = 0;
    constexpr float power = (1200 * .2126f + 560 * .7152f + 170 * .0722f) * 3.14159265358979323846f;
    for (std::uint32_t i = 0; i < 400; ++i)
        for (std::uint32_t j = 0; j < m; ++j) {
            const auto [a, b, c] = normals[j];
            float x = a * .34f * .25f, y = b * .25f * .25f, z = c * .25f * .34f;
            const float v = power * std::sqrt(x * x + y * y + z * z);
            total += v;
            w.push_back(v);
            triangles.push_back({i, j});
        }
    const auto weights_done = std::chrono::steady_clock::now();
    std::vector<Entry> e(n);
    std::vector<double> scaled(n);
    std::vector<std::uint32_t> small, large;
    for (std::uint32_t i = 0; i < n; ++i) {
        e[i].pdf = static_cast<float>(w[i] / total);
        e[i].alias = i;
        scaled[i] = static_cast<double>(w[i]) * n / total;
        (scaled[i] < 1 ? small : large).push_back(i);
    }
    while (!small.empty() && !large.empty()) {
        const auto s = small.back(), l = large.back();
        small.pop_back();
        e[s].threshold = static_cast<float>(scaled[s]);
        e[s].alias = l;
        scaled[l] -= 1 - scaled[s];
        if (scaled[l] < 1) {
            large.pop_back();
            small.push_back(l);
        }
    }
    for (auto i : small)
        e[i].threshold = 1;
    for (auto i : large)
        e[i].threshold = 1;
    const auto done = std::chrono::steady_clock::now();
    double proof = 0;
    for (std::uint32_t i = 0; i < n; ++i)
        proof +=
            e[i].pdf + double(triangles[i].instance == i / m && triangles[i].primitive == i % m);
    using ms = std::chrono::duration<double, std::milli>;
    std::cout << "weights_and_refs_ms=" << ms(weights_done - start).count()
              << " alias_ms=" << ms(done - weights_done).count()
              << " total_ms=" << ms(done - start).count() << " entries=" << n
              << " checksum=" << std::fixed << proof << "\n";
}
