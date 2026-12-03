#include <algorithm>
#include <optional>
#include <string>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/state.hpp"

using nordend::core::EventLoop;
using nordend::fs::Place;
using nordend::ui::KeyEvent;
using nordend::views::Browser;
using nordend::views::format_state;
using nordend::views::parse_state;
using nordend::views::State;

namespace {

using Names = std::vector<std::string>;

Place disk(std::string label, std::string path, std::string uuid) {
    Place place{.section = Place::Section::devices,
                .label = std::move(label),
                .path = std::move(path),
                .icon = "device-floppy"};
    place.disk.uuid = std::move(uuid);
    return place;
}

struct Fixture {
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};

    Fixture() {
        browser.set_places({
            {.label = "Home", .path = "/home/me", .icon = "home", .key = "home"},
            {.label = "Music", .path = "/home/me/Music", .icon = "music", .key = "music"},
            {.label = "Downloads",
             .path = "/home/me/Downloads",
             .icon = "download",
             .key = "downloads"},
            {.label = "File system", .path = "/", .icon = "server", .key = "filesystem"},
            {.section = Place::Section::bookmarks,
             .label = "Notes",
             .path = "/home/me/notes",
             .icon = "folder"},
            disk("data2", "/mnt/data2", "AAAA-1111"),
            disk("timeshift", "/mnt/timeshift", ""),
            disk("stick", "", ""),  // not mounted, no UUID: no name
        });
    }

    Names shown(Place::Section section) {
        Names out;
        for (const Place& place : browser.sidebar().places()) {
            if (place.section == section) {
                out.push_back(place.label);
            }
        }
        return out;
    }

    Place place(const std::string& label) {
        const auto& places = browser.sidebar().places();
        const auto found = std::ranges::find(places, label, &Place::label);
        REQUIRE(found != places.end());
        return *found;
    }

    bool offers(const std::string& id) {
        return std::ranges::any_of(browser.palette_items(),
                                   [&id](const auto& item) { return item.id == id; });
    }
};

KeyEvent alt(xkb_keysym_t keysym) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = {.alt = true};
    return event;
}

}  // namespace

TEST_CASE("sidebar menu: a place moves among the places, and the order is kept") {
    Fixture f;
    f.browser.move_place(f.place("Music"), -1);
    CHECK(f.shown(Place::Section::places) == Names{"Music", "Home", "Downloads", "File system"});
    CHECK(f.browser.state().sidebar_menu.places_order ==
          Names{"music", "home", "downloads", "filesystem"});
    f.browser.move_place(f.place("Music"), -1);  // first already
    CHECK(f.shown(Place::Section::places) == Names{"Music", "Home", "Downloads", "File system"});
    f.browser.move_place(f.place("File system"), 1);  // last already
    CHECK(f.shown(Place::Section::places).back() == "File system");
}

TEST_CASE("sidebar menu: disks go by UUID, else by mount point; one with neither stays") {
    Fixture f;
    f.browser.move_place(f.place("timeshift"), -1);
    CHECK(f.shown(Place::Section::devices) == Names{"timeshift", "data2", "stick"});
    CHECK(f.browser.state().sidebar_menu.devices_order == Names{"/mnt/timeshift", "AAAA-1111"});
    f.browser.move_place(f.place("stick"), -1);
    f.browser.hide_place(f.place("stick"));
    CHECK(f.shown(Place::Section::devices) == Names{"timeshift", "data2", "stick"});
    CHECK(Browser::sidebar_name(f.place("stick")).empty());
    f.browser.hide_place(f.place("data2"));
    CHECK(f.shown(Place::Section::devices) == Names{"timeshift", "stick"});
    CHECK(f.browser.state().sidebar_menu.devices_hidden == Names{"AAAA-1111"});
    f.browser.show_in_sidebar("AAAA-1111");  // back where it was
    CHECK(f.shown(Place::Section::devices) == Names{"timeshift", "data2", "stick"});
}

TEST_CASE("sidebar menu: over config.toml's rules, and brought back from Ctrl+K") {
    Fixture f;
    // config.toml puts the file system first and hides Music, but keeps Downloads it names in
    // both lists.
    f.browser.set_sidebar_rules(
        {.places_order = {"filesystem", "downloads"}, .places_hidden = {"music", "downloads"}});
    CHECK(f.shown(Place::Section::places) == Names{"File system", "Downloads", "Home"});
    CHECK_FALSE(f.offers("reset_sidebar_order"));

    f.browser.move_place(f.place("Home"), -1);  // the menu's order goes first
    CHECK(f.shown(Place::Section::places) == Names{"File system", "Home", "Downloads"});
    f.browser.hide_place(f.place("Downloads"));  // the menu's hide goes over the kept name
    CHECK(f.shown(Place::Section::places) == Names{"File system", "Home"});
    CHECK(f.browser.status_bar().message() ==
          "“Downloads” hidden: Ctrl+K, Show in Sidebar brings it back");

    REQUIRE(f.offers("show_in_sidebar:downloads"));
    CHECK_FALSE(f.offers("show_in_sidebar:music"));  // config.toml's to give back
    const auto items = f.browser.palette_items();
    const auto show =
        std::ranges::find(items, "show_in_sidebar:downloads", &nordend::views::PaletteItem::id);
    CHECK(show->label == "Show in Sidebar: Downloads");
    show->action();
    CHECK(f.shown(Place::Section::places) == Names{"File system", "Home", "Downloads"});

    REQUIRE(f.offers("reset_sidebar_order"));
    f.browser.reset_sidebar_order();
    CHECK(f.shown(Place::Section::places) == Names{"File system", "Downloads", "Home"});
    CHECK_FALSE(f.offers("reset_sidebar_order"));
}

TEST_CASE("sidebar menu: Alt+Up and Alt+Down move the place under the cursor") {
    Fixture f;
    f.browser.sidebar().set_focused(true);
    f.browser.sidebar().set_cursor_to("/home/me/Downloads");
    CHECK(f.browser.key(alt(XKB_KEY_Up), Browser::Clock::now()));
    CHECK(f.shown(Place::Section::places) == Names{"Home", "Downloads", "Music", "File system"});
    CHECK(f.browser.key(alt(XKB_KEY_Up), Browser::Clock::now()));  // the cursor went with it
    CHECK(f.shown(Place::Section::places) == Names{"Downloads", "Home", "Music", "File system"});
    f.browser.sidebar().set_cursor_to("/mnt/data2");
    CHECK(f.browser.key(alt(XKB_KEY_Down), Browser::Clock::now()));
    CHECK(f.shown(Place::Section::devices) == Names{"timeshift", "data2", "stick"});
}

TEST_CASE("sidebar menu: Move Up, Move Down and Hide in a place's and a disk's menu") {
    Fixture f;
    const auto ids = [&f] {
        Names out;
        for (const auto& item : f.browser.context_menu().items()) {
            out.push_back(item.id);
        }
        return out;
    };
    f.browser.place_menu(f.place("Home"), 10.0F, 10.0F);
    CHECK(ids() == Names{"disk_usage", "move_place_up", "move_place_down", "hide_place"});
    CHECK_FALSE(f.browser.context_menu().items()[1].enabled);  // first already
    f.browser.context_menu().close();
    f.browser.place_menu(f.place("stick"), 10.0F, 10.0F);  // no name, no udisks2: no menu
    CHECK_FALSE(f.browser.context_menu().is_open());
}

TEST_CASE("sidebar menu: written to state.toml and given back") {
    State state;
    state.sidebar_menu = {.places_order = {"music", "home"},
                          .places_hidden = {"desktop"},
                          .devices_order = {"AAAA-1111", "/mnt/x \"y\""},
                          .devices_hidden = {"/mnt/timeshift"}};
    const auto read = parse_state(format_state(state), "state.toml");
    CHECK(read.problems.empty());
    CHECK(read.state.sidebar_menu == state.sidebar_menu);
    const auto wrong = parse_state(
        "[sidebar]\nplaces_order = \"music\"\n"
        "places_hidden = [\"music\", 3, \"\", \"music\"]\n",
        "state.toml");
    CHECK(wrong.problems.size() == 1);
    CHECK(wrong.state.sidebar_menu.places_hidden == Names{"music"});

    Fixture f;
    f.browser.apply(state);
    CHECK(f.shown(Place::Section::places) == Names{"Music", "Home", "Downloads", "File system"});
    CHECK(f.shown(Place::Section::devices) == Names{"data2", "stick"});
}

TEST_CASE("sidebar menu: a disk hidden goes, whatever name config.toml's order gives it") {
    Fixture f;
    f.browser.set_sidebar_rules({.devices_order = {"/mnt/data2"}});
    f.browser.hide_place(f.place("data2"));  // its UUID, while config.toml names its mount
    CHECK(f.shown(Place::Section::devices) == Names{"timeshift", "stick"});
}

TEST_CASE("sidebar menu: config.toml still hides after a move") {
    Fixture f;
    f.browser.move_place(f.place("Downloads"), -1);
    f.browser.set_sidebar_rules({.places_hidden = {"music"}});
    CHECK(f.shown(Place::Section::places) == Names{"Home", "Downloads", "File system"});
}

TEST_CASE("sidebar menu: a hidden place keeps its slot through later moves") {
    Fixture f;
    f.browser.hide_place(f.place("Music"));
    f.browser.move_place(f.place("Downloads"), -1);  // over Home, Music's slot kept
    CHECK(f.shown(Place::Section::places) == Names{"Downloads", "Home", "File system"});
    f.browser.show_in_sidebar("music");
    CHECK(f.shown(Place::Section::places) == Names{"Downloads", "Home", "Music", "File system"});
}

TEST_CASE("sidebar menu: Show in Sidebar says when config.toml still hides it") {
    Fixture f;
    f.browser.hide_place(f.place("Music"));
    f.browser.set_sidebar_rules({.places_hidden = {"music"}});
    f.browser.show_in_sidebar("music");
    CHECK(f.browser.status_bar().message() ==
          "“Music” stays hidden: config.toml's [sidebar] hides it");
}

TEST_CASE("sidebar menu: the cursor stays on a disk moved, among entries with its path") {
    Fixture f;
    f.browser.set_places({
        {.section = Place::Section::bookmarks,
         .label = "data2 mark",
         .path = "/mnt/data2",
         .icon = "folder"},
        disk("first", "", "UUID-1"),
        disk("second", "", "UUID-2"),
        disk("data2", "/mnt/data2", "AAAA-1111"),
    });
    f.browser.sidebar().set_focused(true);
    f.browser.sidebar().set_cursor_to(f.place("second"));
    CHECK(f.browser.key(alt(XKB_KEY_Up), Browser::Clock::now()));
    CHECK(f.shown(Place::Section::devices) == Names{"second", "first", "data2"});
    CHECK(f.browser.key(alt(XKB_KEY_Down), Browser::Clock::now()));  // still "second"
    CHECK(f.shown(Place::Section::devices) == Names{"first", "second", "data2"});
    f.browser.sidebar().set_cursor_to(f.place("data2"));
    CHECK(f.browser.key(alt(XKB_KEY_Up), Browser::Clock::now()));
    CHECK(f.browser.key(alt(XKB_KEY_Up), Browser::Clock::now()));
    CHECK(f.shown(Place::Section::devices) == Names{"data2", "first", "second"});
}

TEST_CASE("sidebar menu: the file chooser shows Nordend's arrangement and leaves it alone") {
    Fixture f;
    f.browser.set_pick({}, [](const Browser::Picked& /*picked*/) {}, [] {});
    f.browser.set_sidebar_menu({.places_order = {"filesystem"}, .places_hidden = {"music"}});
    CHECK(f.shown(Place::Section::places) == Names{"File system", "Home", "Downloads"});
    f.browser.move_place(f.place("Home"), -1);
    f.browser.hide_place(f.place("Home"));
    CHECK(f.shown(Place::Section::places) == Names{"File system", "Home", "Downloads"});
    CHECK_FALSE(f.offers("show_in_sidebar:music"));
    f.browser.place_menu(f.place("Home"), 10.0F, 10.0F);
    CHECK_FALSE(f.browser.context_menu().is_open());
}
