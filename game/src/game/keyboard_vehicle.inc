// LOCAL (ETM) 2026-12-18: part of keyboard.cpp. Car and ship, from the game's own Controls pages:
//   gunner (Ghost)  left stick aims, A or right trigger fires, left trigger or X switches the view (ship)
//   driver (Niobe)  left stick steers, right trigger or A accelerates, left trigger or X brakes, B emergency brake,
//                   Y assist (Ghost shoots), right shoulder (black) switches the view, right stick looks left and right
bool Driver() { return kernel::R32(0x3775A4) == 0; }  // the character: 0 Niobe, 1 Ghost

void Vehicle(const Held& h, int, const Place&, float mx, float my, input::Pad& p) {
    auto press = [&](bool on, int a) { if (on) p.analog[a] = 0xFF; };
    if (!Driver()) {
        const float x = std::clamp(mx + float(h.k[D]) - float(h.k[A]), -1.0f, 1.0f);
        const float y = std::clamp(-my + float(h.k[W]) - float(h.k[S]), -1.0f, 1.0f);
        if (x != 0 || y != 0) { p.lx = int16_t(x * 32767.0f); p.ly = int16_t(y * 32767.0f); }
        press(h.k[kLmb] || h.k[kSpace], aA);
        press(h.k[V] || h.k[kRmb], aX);
        return;
    }
    const float x = float(h.k[D]) - float(h.k[A]);
    if (x != 0) p.lx = int16_t(x * 32767.0f);
    press(h.k[W], aRT);
    press(h.k[S], aLT);
    press(h.k[kSpace], aB);
    press(h.k[F] || h.k[kLmb], aY);
    press(h.k[V], aBlack);
    if (mx != 0) p.rx = int16_t(mx * 32767.0f);
}
