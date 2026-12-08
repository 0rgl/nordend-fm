#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/trash.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/state.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::fs::SortKey;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::Folder;
using nordend::views::format_state;
using nordend::views::merged_state;
using nordend::views::parse_state;
using nordend::views::State;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

using Mode = Browser::Mode;
using FolderView = State::FolderView;
using FolderViews = State::FolderViews;

FolderView view_of(const fs::path& folder, State::Mode mode = State::Mode::grid) {
    return {.folder = folder, .mode = mode, .sort_key = SortKey::name, .sort_descending = false};
}

std::vector<std::string> folders_of(const FolderViews& views) {
    std::vector<std::string> out;
    for (const FolderView& view : views.list()) {
        out.push_back(view.folder.string());
    }
    return out;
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

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    return event;
}

const Modifiers kCtrl{.ctrl = true};

// root/{x/{inner/}, y/, z/}, a file in each
struct Fixture {
    TempDir dir;
    fs::path root = dir.path / "root";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};

    explicit Fixture(bool per_folder = true) {
        for (const char* name : {"x/inner", "y", "z"}) {
            fs::create_directories(root / name);
            std::ofstream{root / name / "file.txt"} << "x";
        }
        browser.set_home_trash(dir.path / "Trash");
        browser.set_per_folder(per_folder);
    }

    bool settle() {
        return run_until(loop, [this] { return !browser.loading(); });
    }

    void open(const fs::path& folder) {
        browser.open(folder);
        REQUIRE(settle());
    }

    void press(const KeyEvent& event) {
        CHECK(browser.key(event, Browser::Clock::now()));
        REQUIRE(settle());
    }

    std::shared_ptr<Folder> shown() {
        switch (browser.mode()) {
            case Mode::grid:
                return browser.grid().folder();
            case Mode::details:
                return browser.details().folder();
            case Mode::columns:
                break;
        }
        return browser.columns().focused_folder();
    }

    [[nodiscard]] fs::path where() { return shown()->path(); }

    void put_cursor(const std::string& name) {
        shown()->select_name(name);
        REQUIRE(run_until(loop, [&] {
            const nordend::fs::Entry* entry = shown()->cursor_entry();
            return entry != nullptr && entry->name == name;
        }));
    }
};

}  // namespace

TEST_CASE("folder views: set, found, forgotten, the newest last") {
    FolderViews views;
    CHECK(views.list().empty());
    CHECK(views.find("/a") == nullptr);
    views = views.with(view_of("/a")).with(view_of("/b")).with(view_of("/a", State::Mode::details));
    CHECK(folders_of(views) == std::vector<std::string>{"/b", "/a"});
    REQUIRE(views.find("/a") != nullptr);
    CHECK(views.find("/a")->mode == State::Mode::details);
    const FolderViews less = views.without("/b");
    CHECK(folders_of(less) == std::vector<std::string>{"/a"});
    CHECK(folders_of(views) == std::vector<std::string>{"/b", "/a"});  // never changed in place
    CHECK(views.without("/c") == views);
    CHECK(FolderViews{{view_of("/a"), view_of("/b"), view_of("/a", State::Mode::details)}} ==
          views);
}

TEST_CASE("folder views: past the limit the oldest is forgotten") {
    std::vector<FolderView> many;
    many.reserve(FolderViews::kMax + 3);
    for (std::size_t i = 0; i < FolderViews::kMax + 3; ++i) {
        many.push_back(view_of(std::format("/f{}", i)));
    }
    FolderViews views{many};
    REQUIRE(views.list().size() == FolderViews::kMax);
    CHECK(views.list().front().folder == "/f3");
    views = views.with(view_of("/new"));
    CHECK(views.list().size() == FolderViews::kMax);
    CHECK(views.list().front().folder == "/f4");
    views = views.with(view_of("/f10", State::Mode::details));  // one kept: nothing forgotten
    CHECK(views.list().size() == FolderViews::kMax);
    CHECK(views.list().front().folder == "/f4");
    CHECK(views.list().back().folder == "/f10");
}

TEST_CASE("folder views: written to state.toml and read back; a broken one is left out") {
    State state;
    state.folder_views = FolderViews{{view_of("/home/a/Pictures"),
                                      {.folder = "/srv/code \"q\"",
                                       .mode = State::Mode::details,
                                       .sort_key = SortKey::modified,
                                       .sort_descending = true}}};
    const auto read = parse_state(format_state(state), "state.toml");
    CHECK(read.problems.empty());
    CHECK(read.state.folder_views == state.folder_views);

    const auto broken = parse_state(R"([[folder_view]]
folder = "relative"
mode = "grid"
sort = "name"

[[folder_view]]
folder = "/ok"
mode = "grid"
sort = "size"

[[folder_view]]
folder = "/no-mode"
sort = "name"
)",
                                    "state.toml");
    CHECK(broken.problems.size() == 2);
    CHECK(folders_of(broken.state.folder_views) == std::vector<std::string>{"/ok"});
}

TEST_CASE("folder views: two windows merge them folder by folder") {
    State base;
    base.folder_views = FolderViews{{view_of("/a"), view_of("/b")}};
    State mine = base;
    mine.folder_views = base.folder_views.without("/a").with(view_of("/c"));
    State theirs = base;
    theirs.folder_views = base.folder_views.with(view_of("/d"));
    const State merged = merged_state(base, mine, theirs);
    CHECK(folders_of(merged.folder_views) == std::vector<std::string>{"/b", "/d", "/c"});
    // Nothing set or forgotten here: theirs as they are.
    CHECK(merged_state(base, base, theirs).folder_views == theirs.folder_views);
}

TEST_CASE("folder views: a folder's view and order come back, in another tab too") {
    Fixture f;
    f.open(f.root / "x");
    f.press(key(XKB_KEY_2, kCtrl));  // grid
    f.browser.choose_sort(SortKey::modified, true);
    CHECK(f.browser.has_folder_view());

    f.open(f.root / "y");  // never set: the view and order chosen last
    CHECK(f.browser.mode() == Mode::grid);
    CHECK(f.browser.sort_order().key == SortKey::modified);
    CHECK_FALSE(f.browser.has_folder_view());
    f.press(key(XKB_KEY_3, kCtrl));  // details, here and for the folders not set
    f.browser.choose_sort(SortKey::name, false);

    f.open(f.root / "x");
    CHECK(f.browser.mode() == Mode::grid);
    CHECK(f.browser.sort_order().key == SortKey::modified);
    CHECK(f.browser.sort_order().descending);
    f.open(f.root / "z");
    CHECK(f.browser.mode() == Mode::details);
    CHECK(f.browser.sort_order().key == SortKey::name);

    f.browser.open_tab(f.root / "x", true);
    REQUIRE(f.settle());
    CHECK(f.browser.mode() == Mode::grid);
    CHECK(f.browser.sort_order().key == SortKey::modified);

    // Gone into from the grid, a folder takes its own (here: none, the ones chosen last).
    f.browser.select_tab(0);
    f.open(f.root / "x");
    REQUIRE(f.browser.mode() == Mode::grid);
    f.put_cursor("inner");
    f.press(key(XKB_KEY_Return));
    CHECK(f.where() == f.root / "x" / "inner");
    CHECK(f.browser.mode() == Mode::details);
    f.press(key(XKB_KEY_BackSpace));  // back up into x: its own again
    CHECK(f.where() == f.root / "x");
    CHECK(f.browser.mode() == Mode::grid);

    // What state.toml keeps: the views chosen last, and the folders'.
    const State state = f.browser.state();
    CHECK(state.mode == State::Mode::details);
    CHECK(state.sort_key == SortKey::name);
    CHECK(folders_of(state.folder_views) ==
          std::vector<std::string>{(f.root / "x").string(), (f.root / "y").string()});
}

TEST_CASE("folder views: walking through the columns leaves them columns") {
    Fixture f;
    f.open(f.root / "x");
    f.press(key(XKB_KEY_2, kCtrl));  // x: grid
    f.open(f.root);
    f.press(key(XKB_KEY_1, kCtrl));  // root: columns, chosen last
    f.put_cursor("x");
    f.press(key(XKB_KEY_Right));  // into x, in the columns
    CHECK(f.where() == f.root / "x");
    CHECK(f.browser.mode() == Mode::columns);

    f.open(f.root / "x");  // as from a place or a bookmark: its own view
    CHECK(f.browser.mode() == Mode::grid);
    f.open(f.root);
    CHECK(f.browser.mode() == Mode::columns);
    f.browser.back();  // Back to x: its own view too
    REQUIRE(f.settle());
    CHECK(f.where() == f.root / "x");
    CHECK(f.browser.mode() == Mode::grid);
}

TEST_CASE("folder views: forgotten, a folder takes the views chosen last") {
    Fixture f;
    f.open(f.root / "y");
    f.press(key(XKB_KEY_3, kCtrl));
    f.open(f.root / "x");
    f.press(key(XKB_KEY_2, kCtrl));
    f.open(f.root / "y");
    f.press(key(XKB_KEY_3, kCtrl));  // details chosen last
    f.open(f.root / "x");
    REQUIRE(f.browser.mode() == Mode::grid);
    f.browser.forget_folder_view();
    CHECK(f.browser.mode() == Mode::details);
    CHECK_FALSE(f.browser.has_folder_view());
    f.open(f.root / "y");
    f.open(f.root / "x");
    CHECK(f.browser.mode() == Mode::details);
}

TEST_CASE("folder views: an order chosen leaves the tabs on folders with their own") {
    Fixture f;
    f.open(f.root / "x");
    f.browser.choose_sort(SortKey::size, false);  // x has its own
    f.browser.open_tab(f.root / "y", true);
    REQUIRE(f.settle());
    f.browser.open_tab(f.root / "z", true);
    REQUIRE(f.settle());
    f.browser.choose_sort(SortKey::modified, false);  // z, and y with no order of its own
    f.browser.select_tab(0);
    CHECK(f.browser.sort_order().key == SortKey::size);
    f.browser.select_tab(1);
    CHECK(f.browser.sort_order().key == SortKey::modified);
}

TEST_CASE("folder views: with the key off nothing changes, and nothing is remembered") {
    Fixture f{false};
    State kept;
    kept.folder_views = FolderViews{{view_of(f.root / "x", State::Mode::details)}};
    f.browser.apply(kept);
    f.open(f.root / "y");
    f.press(key(XKB_KEY_2, kCtrl));
    f.browser.choose_sort(SortKey::size, false);
    f.open(f.root / "x");
    CHECK(f.browser.mode() == Mode::grid);  // the tab's view, not the remembered one
    CHECK(f.browser.sort_order().key == SortKey::size);
    CHECK_FALSE(f.browser.has_folder_view());
    CHECK(f.browser.state().folder_views == kept.folder_views);  // kept for when it is on
    f.browser.open_tab(f.root / "z", true);
    REQUIRE(f.settle());
    f.browser.choose_sort(SortKey::modified, false);
    f.browser.select_tab(0);
    CHECK(f.browser.sort_order().key == SortKey::modified);  // one order for the window
}

TEST_CASE("folder views: the trash keeps none") {
    Fixture f;
    f.open(nordend::fs::trash_path());
    f.press(key(XKB_KEY_2, kCtrl));
    CHECK(f.browser.mode() == Mode::grid);
    CHECK_FALSE(f.browser.has_folder_view());
    CHECK(f.browser.state().folder_views.list().empty());
}

TEST_CASE("folder views: tabs brought back take their folders' views and orders") {
    Fixture f;
    State state;
    state.mode = State::Mode::grid;  // chosen last
    state.sort_key = SortKey::name;
    state.folder_views = FolderViews{{{.folder = f.root / "y",
                                       .mode = State::Mode::grid,
                                       .sort_key = SortKey::size,
                                       .sort_descending = true},
                                      view_of(f.root / "x" / "inner", State::Mode::columns)}};
    state.tabs = {{.folder = f.root / "y",
                   .mode = State::Mode::grid,
                   .root = {},
                   .cursor = {},
                   .list_size = {},
                   .grid_icon = {}},
                  {.folder = f.root / "z",
                   .mode = State::Mode::columns,
                   .root = f.root,
                   .cursor = {},
                   .list_size = {},
                   .grid_icon = {}},
                  {.folder = f.root / "x" / "inner",
                   .mode = State::Mode::grid,
                   .root = f.root,
                   .cursor = {},
                   .list_size = {},
                   .grid_icon = {}}};
    f.browser.apply(state);
    REQUIRE(f.browser.restore_tabs(state.tabs, 0, {.folder = f.dir.path, .opened = {}}));
    REQUIRE(f.settle());
    CHECK(f.browser.mode() == Mode::grid);
    CHECK(f.browser.sort_order().key == SortKey::size);
    f.browser.select_tab(1);  // columns, unfolded, in the order chosen last
    CHECK(f.browser.mode() == Mode::columns);
    CHECK(f.browser.sort_order().key == SortKey::name);
    // A tab in the background unfolds its columns as their watches come in.
    CHECK(run_until(f.loop, [&] { return f.browser.columns().column_count() >= 2; }));
    f.browser.select_tab(2);  // its own view, columns, unfolded from the root
    CHECK(f.browser.mode() == Mode::columns);
    CHECK(run_until(f.loop, [&] { return f.browser.columns().column_count() >= 3; }));
}

TEST_CASE("folder views: turned on live, the folder shown takes its own") {
    Fixture f{false};
    State kept;
    kept.folder_views = FolderViews{{view_of(f.root / "x", State::Mode::details)}};
    f.browser.apply(kept);
    f.open(f.root / "x");
    REQUIRE(f.browser.mode() == Mode::columns);
    f.browser.set_per_folder(true);
    CHECK(f.browser.mode() == Mode::details);
    f.browser.set_per_folder(false);  // back to the view the tab had
    CHECK(f.browser.mode() == Mode::columns);
    CHECK(f.browser.state().mode == State::Mode::columns);
}

TEST_CASE("folder views: one dropped to make room is not taken as forgotten") {
    std::vector<FolderView> full;
    full.reserve(FolderViews::kMax);
    for (std::size_t i = 0; i < FolderViews::kMax; ++i) {
        full.push_back(view_of(std::format("/f{}", i)));
    }
    State base;
    base.folder_views = FolderViews{full};
    State mine = base;
    mine.folder_views = base.folder_views.with(view_of("/new"));  // /f0 makes room
    State theirs = base;
    theirs.folder_views = base.folder_views.with(view_of("/f0", State::Mode::details));
    const State merged = merged_state(base, mine, theirs);
    REQUIRE(merged.folder_views.find("/f0") != nullptr);
    CHECK(merged.folder_views.find("/f0")->mode == State::Mode::details);
    CHECK(merged.folder_views.find("/new") != nullptr);
}

TEST_CASE("folder views: a 'descending' that is not true or false is reported") {
    const auto read = parse_state(
        "[[folder_view]]\nfolder = \"/x\"\nmode = \"grid\"\nsort = \"size\"\ndescending = 1\n",
        "state.toml");
    CHECK(read.problems.size() == 1);
    CHECK(read.state.folder_views.list().empty());
}
