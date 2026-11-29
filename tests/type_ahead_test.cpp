#include "nordend/views/type_ahead.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_model.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::first_starting;
using nordend::views::Folder;
using nordend::views::TypeAhead;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

std::vector<nordend::fs::Entry> entries_named(const std::vector<std::string>& names) {
    std::vector<nordend::fs::Entry> entries;
    for (const std::string& name : names) {
        nordend::fs::Entry entry;
        entry.name = name;
        entries.push_back(entry);
    }
    return entries;
}

bool run_until(EventLoop& loop, const std::function<bool()>& done) {
    bool ok = false;
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            ok = true;
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(5s, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return ok;
}

KeyEvent typed(const std::string& text) {
    KeyEvent event;
    event.keysym = text == " " ? XKB_KEY_space : XKB_KEY_a;  // the views look at text, not this
    event.text = text;
    return event;
}

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    return event;
}

// root/{apple/, raspberry.jpg, razor.txt, Żaba.txt, .razzle}
struct Fixture {
    TempDir dir;
    fs::path root = dir.path / "root";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    Browser::Clock::time_point now = Browser::Clock::now();

    explicit Fixture(Browser::Mode mode = Browser::Mode::grid) {
        fs::create_directories(root / "apple");
        for (const char* name : {"raspberry.jpg", "razor.txt", "Żaba.txt", ".razzle"}) {
            std::ofstream{root / name} << "x";
        }
        browser.set_home_trash(dir.path / "Trash");
        browser.set_show_hidden(false);
        browser.open(root);
        browser.set_mode(mode);
        REQUIRE(settle());
        shown()->select_name("apple");
        REQUIRE(run_until(loop, [this] { return cursor() == "apple"; }));
        browser.status_bar().clear_message();  // "Hidden files hidden"
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    // Presses event a moment after the last key.
    bool press(const KeyEvent& event, std::chrono::milliseconds after = 100ms) {
        now += after;
        const bool handled = browser.key(event, now);
        REQUIRE(settle());
        return handled;
    }

    void type(const std::string& text) {
        for (const char c : text) {
            CHECK(press(typed(std::string(1, c))));
        }
    }

    std::shared_ptr<Folder> shown() {
        switch (browser.mode()) {
            case Browser::Mode::grid:
                return browser.grid().folder();
            case Browser::Mode::details:
                return browser.details().folder();
            case Browser::Mode::columns:
                break;
        }
        return browser.columns().focused_folder();
    }

    [[nodiscard]] std::string cursor() {
        const nordend::fs::Entry* const entry = shown()->cursor_entry();
        return entry != nullptr ? entry->name : "";
    }

    [[nodiscard]] std::string status() { return browser.status_bar().message(); }
};

}  // namespace

TEST_CASE("type ahead: the first name that starts with the text, case aside") {
    const auto entries =
        entries_named({"apple", "Raspberry.jpg", "razor.txt", "Żaba.txt", "ćma", "x"});
    CHECK(first_starting(entries, "ras") == 1);
    CHECK(first_starting(entries, "RAZ") == 2);
    CHECK(first_starting(entries, "r") == 1);
    CHECK(first_starting(entries, "żab") == 3);
    CHECK(first_starting(entries, "ĆM") == 4);
    CHECK(first_starting(entries, "razor.txt") == 2);
    CHECK_FALSE(first_starting(entries, "razor.txt2"));
    CHECK_FALSE(first_starting(entries, "pple"));  // only the start
    CHECK_FALSE(first_starting(entries, ""));
    CHECK_FALSE(first_starting({}, "a"));
}

TEST_CASE("type ahead: a byte that is not UTF-8 matches only itself") {
    const auto entries = entries_named({"\xC9t\xE9", "\xC3", "\xC3\xA9t\xC3\xA9"});
    CHECK(first_starting(entries, "\xC9") == 0);
    CHECK(first_starting(entries, "\xC3\x89") == 2);  // É: é, not the byte 0xC9
    CHECK(first_starting(entries, "\xC3") == 1);
}

TEST_CASE("type ahead: overlong, surrogate and past-Unicode bytes match only themselves") {
    const auto entries = entries_named({"\xC1\x81x", "\xF4\x90\x82\x80", "\xED\xA0\x80"});
    CHECK_FALSE(first_starting(entries, "a"));     // C1 81: an overlong "A"
    CHECK_FALSE(first_starting(entries, "\x80"));  // F4 90 82 80: past U+10FFFF
    CHECK(first_starting(entries, "\xC1") == 0);
    CHECK(first_starting(entries, "\xF4\x90\x82\x80") == 1);
    CHECK(first_starting(entries, "\xED\xA0\x80") == 2);  // a surrogate, byte for byte
}

TEST_CASE("type ahead: a pause, another folder, Backspace") {
    TypeAhead ahead;
    const fs::path a{"/a"};
    const fs::path b{"/b"};
    const auto start = TypeAhead::Clock::now();
    CHECK_FALSE(ahead.active(a, start));
    CHECK(ahead.type(a, "r", start));
    CHECK(ahead.type(a, "a", start + 900ms));
    CHECK(ahead.text() == "ra");
    CHECK(ahead.active(a, start + 1800ms));
    CHECK_FALSE(ahead.active(a, start + 1900ms));
    CHECK_FALSE(ahead.active(b, start + 1000ms));
    CHECK(ahead.type(a, "z", start + 2000ms));  // after the pause: a new text
    CHECK(ahead.text() == "z");
    CHECK(ahead.type(b, "ó", start + 2100ms));  // another folder: a new text
    CHECK(ahead.text() == "ó");
    CHECK(ahead.type(b, "w", start + 2200ms));
    CHECK(ahead.erase(b, start + 2300ms));
    CHECK(ahead.text() == "ó");
    CHECK(ahead.erase(b, start + 2400ms));  // the whole of a character of two bytes
    CHECK(ahead.text().empty());
    CHECK_FALSE(ahead.erase(b, start + 2500ms));
    CHECK_FALSE(ahead.type(b, "", start));
    CHECK_FALSE(ahead.type(b, "\t", start));
    CHECK_FALSE(ahead.type(b, "\x7F", start));
}

TEST_CASE("type ahead: typing moves the cursor in every view") {
    for (const Browser::Mode mode :
         {Browser::Mode::columns, Browser::Mode::grid, Browser::Mode::details}) {
        CAPTURE(static_cast<int>(mode));
        Fixture f{mode};
        f.type("ras");
        CHECK(f.cursor() == "raspberry.jpg");
        CHECK(f.shown()->selected_names() == std::vector<std::string>{"raspberry.jpg"});
        CHECK(f.status() == "ras");
        f.press(typed("z"));  // "rasz": nothing, the cursor stays
        CHECK(f.cursor() == "raspberry.jpg");
        CHECK(f.status() == "rasz");
        CHECK(f.press(key(XKB_KEY_BackSpace)));
        CHECK(f.press(key(XKB_KEY_BackSpace)));
        f.press(typed("z"));
        CHECK(f.cursor() == "razor.txt");
        CHECK(f.status() == "raz");
        f.press(typed("ż"), 1500ms);  // after a pause, a new text
        CHECK(f.cursor() == "Żaba.txt");
        CHECK(f.status() == "ż");
        CHECK(f.shown()->path() == f.root);
    }
}

TEST_CASE("type ahead: Escape drops the text, and the next key starts again") {
    Fixture f;
    f.type("ra");
    CHECK(f.cursor() == "raspberry.jpg");
    CHECK(f.press(key(XKB_KEY_Escape)));
    CHECK(f.status().empty());
    f.type("a");
    CHECK(f.cursor() == "apple");
    CHECK(f.status() == "a");
}

TEST_CASE("type ahead: Backspace goes up once nothing is typed") {
    Fixture f;
    f.type("r");
    CHECK(f.press(key(XKB_KEY_BackSpace)));  // takes the r off
    CHECK(f.shown()->path() == f.root);
    CHECK(f.status().empty());
    f.press(key(XKB_KEY_BackSpace));
    CHECK(f.shown()->path() == f.dir.path);
}

TEST_CASE("type ahead: Backspace held down stops at the empty text") {
    Fixture f;
    f.type("ra");
    KeyEvent held = key(XKB_KEY_BackSpace);
    CHECK(f.press(held));
    held.repeat = true;
    for (int i = 0; i < 5; ++i) {
        CHECK(f.press(held, 30ms));
    }
    CHECK(f.shown()->path() == f.root);
    CHECK(f.status().empty());
    f.press(key(XKB_KEY_BackSpace), 300ms);  // pressed again: up
    CHECK(f.shown()->path() == f.dir.path);
}

TEST_CASE("type ahead: Escape drops the text before a file chooser's Cancel") {
    Fixture f;
    int cancelled = 0;
    f.browser.set_pick({}, [](const Browser::Picked& /*picked*/) {}, [&] { ++cancelled; });
    f.browser.open(f.root);
    REQUIRE(f.settle());
    f.now += TypeAhead::kPause;
    f.type("ra");
    CHECK(f.cursor() == "raspberry.jpg");
    f.press(key(XKB_KEY_Escape));
    CHECK(cancelled == 0);
    CHECK(f.status().empty());
    f.press(key(XKB_KEY_Escape));
    CHECK(cancelled == 1);
}

TEST_CASE("type ahead: another tab starts afresh, on the same folder too") {
    Fixture f;
    f.press(key(XKB_KEY_t, Modifiers{.ctrl = true}));
    f.type("ra");
    CHECK(f.cursor() == "raspberry.jpg");
    f.browser.select_tab(0);  // as a click on its tab
    REQUIRE(f.settle());
    CHECK(f.status().empty());
    f.type("a");
    CHECK(f.cursor() == "apple");
}

TEST_CASE("type ahead: hidden entries count only while shown") {
    Fixture f;
    f.type(".r");
    CHECK(f.cursor() == "apple");
    f.browser.set_show_hidden(true);
    REQUIRE(f.settle());
    f.now += TypeAhead::kPause;
    f.type(".r");
    CHECK(f.cursor() == ".razzle");
}

TEST_CASE("type ahead: Space keeps Quick Look, and another key ends the text") {
    Fixture f;
    f.type("ra");
    f.press(typed(" "));
    CHECK(f.browser.quick_look().is_open());
    CHECK(f.cursor() == "raspberry.jpg");
    CHECK(f.status().empty());
    f.press(key(XKB_KEY_Escape));
    CHECK_FALSE(f.browser.quick_look().is_open());

    f.type("raz");
    CHECK(f.cursor() == "razor.txt");
    f.press(key(XKB_KEY_Home));  // the arrows' kin end it
    CHECK(f.cursor() == "apple");
    CHECK(f.status().empty());
    f.type("r");
    CHECK(f.cursor() == "raspberry.jpg");
}

TEST_CASE("type ahead: Ctrl and Alt keys are not typed") {
    Fixture f;
    KeyEvent event = typed("r");
    event.modifiers = Modifiers{.alt = true};
    f.press(event);
    CHECK(f.cursor() == "apple");
    CHECK(f.status().empty());
}
