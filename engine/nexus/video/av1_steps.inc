// SPDX-License-Identifier: GPL-3.0-or-later
// The steps of the inverse transforms, over B (a turn), H (a sum and a difference), Plus, Minus and Set, which av1_transform.inc has for
// 32-bit numbers and av1_transform16.inc for 16-bit ones. Included by both. The steps are those of the specification's section 7.13.
template <int n, class F, int... i> AV1_IN void EachIn(F&& f, std::integer_sequence<int, i...>) { (f(std::integral_constant<int, i>{}), ...); }
template <int n, class F> AV1_IN void Each(F&& f) { EachIn<n>(f, std::make_integer_sequence<int, n>{}); }

template <int n> void Dct(V* T, const Range& r) {
    { V c[1 << n]; for (int i = 0; i < 1 << n; ++i) c[i] = T[i]; Each<(1 << n)>([&](auto i) { T[i] = c[Brev(n, i)]; }); }
    if constexpr (n == 6) Each<16>([&](auto i) { B<63 - 4 * Brev(4, i), false>(T[32 + i], T[63 - i]); });
    if constexpr (n >= 5) Each<8>([&](auto i) { B<6 + (Brev(3, 7 - i) << 3), false>(T[16 + i], T[31 - i]); });
    if constexpr (n == 6) Each<16>([&](auto i) { H(T[32 + i * 2], T[33 + i * 2], i & 1, r); });
    if constexpr (n >= 4) Each<4>([&](auto i) { B<12 + (Brev(2, 3 - i) << 4), false>(T[8 + i], T[15 - i]); });
    if constexpr (n >= 5) Each<8>([&](auto i) { H(T[16 + 2 * i], T[17 + 2 * i], i & 1, r); });
    if constexpr (n == 6) Each<4>([&](auto i) { Each<2>([&](auto j) { B<60 - 16 * Brev(2, i) + 64 * j, true>(T[62 - i * 4 - j], T[33 + i * 4 + j]); }); });
    if constexpr (n >= 3) Each<2>([&](auto i) { B<56 - 32 * i, false>(T[4 + i], T[7 - i]); });
    if constexpr (n >= 4) Each<4>([&](auto i) { H(T[8 + 2 * i], T[9 + 2 * i], i & 1, r); });
    if constexpr (n >= 5) Each<2>([&](auto i) { Each<2>([&](auto j) { B<24 + (j << 6) + ((1 - i) << 5), true>(T[30 - 4 * i - j], T[17 + 4 * i + j]); }); });
    if constexpr (n == 6) Each<8>([&](auto i) { Each<2>([&](auto j) { H(T[32 + i * 4 + j], T[35 + i * 4 - j], i & 1, r); }); });
    B<32, true>(T[0], T[1]);
    B<48, false>(T[2], T[3]);
    if constexpr (n >= 3) { H(T[4], T[5], false, r); H(T[6], T[7], true, r); }
    if constexpr (n >= 4) Each<2>([&](auto i) { B<48 + 64 * i, true>(T[14 - i], T[9 + i]); });
    if constexpr (n >= 5) Each<4>([&](auto i) { Each<2>([&](auto j) { H(T[16 + 4 * i + j], T[19 + 4 * i - j], i & 1, r); }); });
    if constexpr (n == 6) Each<2>([&](auto i) { Each<4>([&](auto j) { B<56 - i * 32 + (j >> 1) * 64, true>(T[61 - i * 8 - j], T[34 + i * 8 + j]); }); });
    H(T[0], T[3], false, r); H(T[1], T[2], false, r);
    if constexpr (n >= 3) B<32, true>(T[6], T[5]);
    if constexpr (n >= 4) Each<2>([&](auto i) { Each<2>([&](auto j) { H(T[8 + 4 * i + j], T[11 + 4 * i - j], i, r); }); });
    if constexpr (n >= 5) Each<4>([&](auto i) { B<48 + (i >> 1) * 64, true>(T[29 - i], T[18 + i]); });
    if constexpr (n == 6) Each<4>([&](auto i) { Each<4>([&](auto j) { H(T[32 + 8 * i + j], T[39 + 8 * i - j], i & 1, r); }); });
    if constexpr (n >= 3) Each<4>([&](auto i) { H(T[i], T[7 - i], false, r); });
    if constexpr (n >= 4) Each<2>([&](auto i) { B<32, true>(T[13 - i], T[10 + i]); });
    if constexpr (n >= 5) Each<2>([&](auto i) { Each<4>([&](auto j) { H(T[16 + i * 8 + j], T[23 + i * 8 - j], i, r); }); });
    if constexpr (n == 6) Each<8>([&](auto i) { B<(i < 4 ? 48 : 112), true>(T[59 - i], T[36 + i]); });
    if constexpr (n >= 4) Each<8>([&](auto i) { H(T[i], T[15 - i], false, r); });
    if constexpr (n >= 5) Each<4>([&](auto i) { B<32, true>(T[27 - i], T[20 + i]); });
    if constexpr (n == 6) Each<8>([&](auto i) { H(T[32 + i], T[47 - i], false, r); H(T[48 + i], T[63 - i], true, r); });
    if constexpr (n >= 5) Each<16>([&](auto i) { H(T[i], T[31 - i], false, r); });
    if constexpr (n == 6) Each<8>([&](auto i) { B<32, true>(T[55 - i], T[40 + i]); });
    if constexpr (n == 6) Each<32>([&](auto i) { H(T[i], T[63 - i], false, r); });
}
template <int n> AV1_IN void AdstIn(V* T) { V c[1 << n]; for (int i = 0; i < 1 << n; ++i) c[i] = T[i]; Each<(1 << n)>([&](auto i) { T[i] = c[i & 1 ? i - 1 : (1 << n) - i - 1]; }); }
template <int n> AV1_IN void AdstOut(V* T) {
    V c[1 << n];
    for (int i = 0; i < 1 << n; ++i) c[i] = T[i];
    Each<(1 << n)>([&](auto k) {
        constexpr int i = k, x = ((((i & 1) ^ (i >> 1 & 1)) << 3) | (((i >> 1 & 1) ^ (i >> 2 & 1)) << 2) | (((i >> 2 & 1) ^ (i >> 3 & 1)) << 1) | (i >> 3 & 1)) >> (4 - n);
        T[i] = i & 1 ? Minus(Set(0), c[x]) : c[x];
    });
}
void Adst8(V* T, const Range& r) {
    AdstIn<3>(T);
    Each<4>([&](auto i) { B<60 - 16 * i, true>(T[2 * i], T[2 * i + 1]); });
    for (int i = 0; i < 4; ++i) H(T[i], T[4 + i], false, r);
    Each<2>([&](auto i) { B<48 - 32 * i, true>(T[4 + 3 * i], T[5 + i]); });
    for (int i = 0; i < 2; ++i) for (int j = 0; j < 2; ++j) H(T[4 * j + i], T[2 + 4 * j + i], false, r);
    B<32, true>(T[2], T[3]);
    B<32, true>(T[6], T[7]);
    AdstOut<3>(T);
}
void Adst16(V* T, const Range& r) {
    AdstIn<4>(T);
    Each<8>([&](auto i) { B<62 - 8 * i, true>(T[2 * i], T[2 * i + 1]); });
    for (int i = 0; i < 8; ++i) H(T[i], T[8 + i], false, r);
    Each<2>([&](auto i) { B<56 - 32 * i, true>(T[8 + 2 * i], T[9 + 2 * i]); B<8 + 32 * i, true>(T[13 + 2 * i], T[12 + 2 * i]); });
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 2; ++j) H(T[8 * j + i], T[4 + 8 * j + i], false, r);
    Each<2>([&](auto i) { Each<2>([&](auto j) { B<48 - 32 * i, true>(T[4 + 8 * j + 3 * i], T[5 + 8 * j + i]); }); });
    for (int i = 0; i < 2; ++i) for (int j = 0; j < 4; ++j) H(T[4 * j + i], T[2 + 4 * j + i], false, r);
    Each<4>([&](auto i) { B<32, true>(T[2 + 4 * i], T[3 + 4 * i]); });
    AdstOut<4>(T);
}
