// What an app sent to the background does with its game (background.hpp), against a made-up game that
// saves, parks and stops; and that the frames held meanwhile keep the vertices they name (kept_geometry.hpp).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "background.hpp"
#include "kept_geometry.hpp"

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}

// Looked at every 10 ms, as the main loop does. The game parks 20 ms after it is asked, and its save goes
// on only while it runs.
struct World {
    billy::Background background;
    uint64_t ms = 5000;
    int64_t save_left = 0;  // ms of the game's time
    bool away = false, menu = false, asked = false, parks = true;
    uint64_t asked_at = 0;
    std::string did;  // each act as it came

    bool parked() const { return menu || (asked && parks && ms - asked_at >= 20); }
    void pass() {
        const bool running = !parked();
        const billy::Background::Act a = background.look({away, save_left > 0, !running, ms});
        const auto say = [&](bool on, const char* what) {
            if (on) did += (did.empty() ? "" : " ") + std::string(what);
        };
        say(a.enter, "enter"), say(a.go_on, "go-on"), say(a.park, "park"), say(a.finish, "finish"), say(a.over, "over"), say(a.back, "back"),
            say(a.dropped, "dropped");
        if (a.park) asked = true, asked_at = ms;
        if (a.finish) save_left = 0;  // (card_finish_now)
        if (a.back) asked = false;
        if (running && !asked && save_left > 0) save_left -= 10;
        ms += 10;
    }
    void run(uint64_t n) {
        for (const uint64_t end = ms + n; ms < end;) pass();
    }
    std::string take() { return std::exchange(did, {}); }
};
}  // namespace

int main() {
    {
        World w;
        w.run(100);
        check(w.take().empty() && !w.background.going_on(), "in front: nothing to do");
        w.away = true, w.pass();
        check(w.take() == "enter park" && !w.background.going_on(), "no save under way: the game is asked to park at once");
        w.run(5000);
        check(w.take() == "finish over", "and once it has, its files are written, once");
        w.away = false, w.run(100);
        check(w.take() == "back", "in front again it goes on, with every picture it had");
    }
    {
        World w;
        w.save_left = 800;
        w.away = true, w.pass();
        check(w.take() == "enter go-on" && w.background.going_on(), "a save under way: the game goes on");
        w.run(700);
        check(w.take().empty() && w.background.going_on(), "until the save's end");
        w.run(200);
        check(w.take() == "park finish over" && w.save_left <= 0 && !w.background.going_on(), "and then parks");
        w.away = false, w.pass();
        check(w.take() == "back dropped", "in front again, the frames dropped are told of");
        w.away = true, w.pass(), w.away = false, w.pass();
        check(w.take() == "enter park back", "and not a second time");
    }
    {
        World w;
        w.save_left = 60'000;
        const uint64_t from = w.ms;
        w.away = true;
        while (w.background.going_on() || w.ms == from) w.pass();
        check(w.ms - from >= billy::Background::kMostMs && w.ms - from <= billy::Background::kMostMs + 20 && w.take() == "enter go-on park",
              "a save longer than the limit: parked at the limit");
        w.run(100);
        check(w.take() == "finish over" && w.save_left == 0, "and what is under way is made whole there");
    }
    {
        World w;
        w.save_left = 2000;
        w.away = true, w.run(500), w.away = false, w.run(100);
        check(w.take() == "enter go-on back dropped" && !w.asked && w.save_left > 0, "back in the middle of the save: it was never parked and goes on");
        w.away = true, w.run(1000);
        check(w.take() == "enter go-on" && w.background.going_on(), "left once more: the whole time again");
    }
    {
        World w;
        w.menu = true, w.save_left = 500;
        w.away = true, w.pass();
        check(w.take() == "enter park finish over" && w.save_left == 0, "the menu open, the game parked in mid-save: the change under way is made at once");
        w.away = false, w.pass();
        check(w.take() == "back", "and nothing was dropped");
    }
    {
        World w;
        w.save_left = 500;
        w.away = true, w.run(100), w.menu = true, w.run(50);
        check(w.take() == "enter go-on park finish over", "the menu's own pause comes while the save goes on: no wait for a game that stands still");
    }
    {
        World w;
        w.parks = false;
        w.away = true, w.run(billy::Background::kParkMs + 100);
        check(w.take() == "enter park over", "a game that doesn't park isn't waited for");
        w.parks = true, w.run(100);
        check(w.take() == "finish", "though its files are written if it does later");
    }
    {
        World w;
        w.save_left = 60'000;
        w.away = true, w.run(100), w.ms += 3'600'000, w.pass();
        check(w.take() == "enter go-on park", "stopped by the system for an hour meanwhile: the time is up");
    }
    {
        // Frames go on being recorded, and none is drawn: a place freed in the first of them isn't another's yet.
        using Kept = billy::gx::KeptGeometry;
        auto kept = std::make_unique<Kept>();
        Kept::Held held;
        std::vector<uint8_t> gpu[Kept::kRows];
        uint64_t number = 1;
        const auto begin = [&] {
            billy::gx::Frame f;
            kept->begin_frame(f, ++number);
            return f;
        };
        const auto draw = [&](const billy::gx::Frame& f) {
            uint8_t* to[Kept::kRows];
            for (unsigned r = 0; r < Kept::kRows; ++r) gpu[r].resize(kept->room_bytes()), to[r] = gpu[r].data();
            kept->copy(f, held, to);
        };
        draw(begin());
        check(kept->place(Kept::kIndices, 3) == Kept::kNone, "the kept geometry has no room before the first frame that asks");
        draw(begin());
        const uint32_t at = kept->place(Kept::kIndices, 3);
        const uint32_t was[3] = {7, 8, 9}, other[3] = {1, 2, 3};
        kept->write(Kept::kIndices, at, was, 3);
        const billy::gx::Frame names = begin();  // (it draws what lies there)
        kept->release(Kept::kIndices, at, 3, number);
        bool given = false;
        const auto look = [&] {
            const uint32_t now = kept->place(Kept::kIndices, 3);
            given |= now == at;
            if (now != Kept::kNone) kept->write(Kept::kIndices, now, other, 3), kept->release(Kept::kIndices, now, 3, number);
        };
        billy::gx::Frame last;
        for (int i = 0; i < 180; ++i) last = begin(), look();
        draw(names);
        check(at != Kept::kNone && !given && std::memcmp(gpu[Kept::kIndices].data() + size_t{at} * 4, was, sizeof was) == 0,
              "three seconds of frames wait to be drawn: the first still finds its indices");
        draw(last);
        for (int i = 0; i < 20; ++i) last = begin(), draw(last), look();
        check(given, "and once they are drawn, the place is used again");
        for (int i = 0; i < 20; ++i) draw(begin());  // (every place freed so far is back)
        const uint32_t room = kept->place(Kept::kIndices, 3);
        kept->release(Kept::kIndices, room, 3, number);
        for (int i = 0; i < 20; ++i) kept->done(begin().kept_number);
        check(room != Kept::kNone && kept->place(Kept::kIndices, 3) == room, "and so it is where the frames are dropped, none drawn");
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
