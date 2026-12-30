// Cuts a shape to the side of a line where dist() isn't negative (Sutherland-Hodgman). `P` needs lerp(a, b, t). No game code.
#pragma once
#include <vector>

template <class P, class D> void cut_shape(std::vector<P> &shape, D dist) {
    static thread_local std::vector<P> out;
    out.clear();
    for (size_t i = 0; i < shape.size(); i++) {
        const P &a = shape[i], &b = shape[(i + 1) % shape.size()];
        float da = dist(a), db = dist(b);
        if (da >= 0) out.push_back(a);
        if ((da >= 0) != (db >= 0)) out.push_back(P::lerp(a, b, da / (da - db)));
    }
    shape.swap(out);
}
