#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "temp_dir.hpp"

using nordend::core::EventLoop;
using nordend::test::TempDir;
using nordend::ui::KeyEvent;
using nordend::ui::Modifiers;
using nordend::views::Browser;
using nordend::views::Folder;
using nordend::views::RenamePanel;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

constexpr std::int32_t kWidth = 1000;
constexpr std::int32_t kHeight = 760;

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

KeyEvent key(xkb_keysym_t keysym, Modifiers modifiers = {}, std::string text = {}) {
    KeyEvent event;
    event.keysym = keysym;
    event.modifiers = modifiers;
    event.text = std::move(text);
    return event;
}

Names listing(const fs::path& directory) {
    Names names;
    for (const fs::directory_entry& entry : fs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

const Modifiers kAlt{.alt = true};
const Modifiers kCtrl{.ctrl = true};
const Modifiers kShift{.shift = true};

// photos/{IMG_1.jpg, IMG_2.jpg, P1.ORF, P1.ORF.xmp, notes.txt}, shown in the details view.
struct Fixture {
    TempDir dir;
    fs::path photos = dir.path / "photos";
    EventLoop loop;
    nordend::core::WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop,    pool,
                    watcher, nordend::fs::MimeDatabase::load(),
                    [] {},   [](nordend::ui::CursorShape /*shape*/) {}};
    std::shared_ptr<Folder> shown;

    Fixture() {
        fs::create_directories(photos);
        for (const char* name : {"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "notes.txt"}) {
            std::ofstream{photos / name} << name;
        }
        browser.set_home_trash(dir.path / "Trash");
        browser.open(photos);
        browser.set_mode(Browser::Mode::details);
        REQUIRE(settle());
        shown = browser.details().folder();
    }

    bool settle() {
        return run_until(
            loop, [this] { return !browser.loading() && !browser.rename_panel().planning(); });
    }

    void press(const KeyEvent& event) {
        CHECK(browser.key(event, Browser::Clock::now()));
        REQUIRE(settle());
    }

    void type(const std::string& text) { press(key(XKB_KEY_NoSymbol, {}, text)); }

    void select(const Names& names) {
        std::vector<std::size_t> rows;
        for (std::size_t i = 0; i < shown->entries().size(); ++i) {
            if (std::ranges::find(names, shown->entries()[i].name) != names.end()) {
                rows.push_back(i);
            }
        }
        REQUIRE(rows.size() == names.size());
        shown->select_rows(rows, false);
    }

    // Selects names and opens the card with Shift+F2.
    void open(const Names& names) {
        select(names);
        press(key(XKB_KEY_F2, kShift));
        REQUIRE(browser.rename_panel().is_open());
    }

    [[nodiscard]] Names renamed_to() const {
        Names names;
        for (const auto& item : browser.rename_panel().plan().items) {
            names.push_back(item.to);
        }
        return names;
    }
};

}  // namespace

TEST_CASE("rename panel: Shift+F2 opens it, for one entry too; F2 never does") {
    Fixture f;
    f.shown->select_name("IMG_1.jpg");
    f.press(key(XKB_KEY_F2));
    CHECK_FALSE(f.browser.rename_panel().is_open());
    CHECK(f.browser.name_editor().active());
    f.press(key(XKB_KEY_Escape));
    f.press(key(XKB_KEY_F2, kShift));
    REQUIRE(f.browser.rename_panel().is_open());
    CHECK(f.browser.rename_panel().plan().items.size() == 1);
    f.press(key(XKB_KEY_Escape));

    f.select({"IMG_1.jpg", "IMG_2.jpg"});
    f.press(key(XKB_KEY_F2));
    CHECK_FALSE(f.browser.rename_panel().is_open());
    CHECK(f.browser.name_editor().active());
    f.press(key(XKB_KEY_Escape));

    f.open({"IMG_1.jpg", "IMG_2.jpg"});
    CHECK(f.browser.rename_panel().plan().items.size() == 2);
    CHECK_FALSE(f.browser.rename_panel().ready());  // nothing changes yet
    f.press(key(XKB_KEY_Escape));
    CHECK_FALSE(f.browser.rename_panel().is_open());
    CHECK(listing(f.photos) ==
          Names{"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "notes.txt"});
}

TEST_CASE("F2 with several: one name in place, numbers by extension, one Ctrl+Z") {
    Fixture f;
    nordend::views::NameEditor& editor = f.browser.name_editor();
    f.select({"notes.txt", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "IMG_1.jpg"});
    const auto notes =
        std::ranges::find(f.shown->entries(), "notes.txt", &nordend::fs::Entry::name);
    f.shown->set_cursor(static_cast<std::size_t>(notes - f.shown->entries().begin()),
                        nordend::views::SelectMode::keep);
    f.press(key(XKB_KEY_F2));
    REQUIRE(editor.active());
    // Over the topmost, without its extension, all of it selected; the cursor goes there.
    CHECK(editor.slot().name == "IMG_1.jpg");
    CHECK(editor.field().text() == "IMG_1");
    CHECK(editor.field().selected_text() == "IMG_1");
    REQUIRE(f.shown->cursor_entry() != nullptr);
    CHECK(f.shown->cursor_entry()->name == "IMG_1.jpg");
    CHECK(f.shown->selected_count() == 5);

    f.type("a/b");
    f.press(key(XKB_KEY_Return));  // refused at once
    CHECK(editor.active());
    CHECK(f.browser.status_bar().message() == "A name cannot contain /");
    f.press(key(XKB_KEY_a, kCtrl));
    f.type("Trip");
    f.press(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&] { return !editor.active(); }));
    CHECK(listing(f.photos) ==
          Names{"Trip 1.jpg", "Trip 2.jpg", "Trip.ORF", "Trip.ORF.xmp", "Trip.txt"});
    CHECK(f.browser.status_bar().message() == "Renamed 4 items; 1 darktable sidecar followed");
    // All five stay selected, the sidecar that followed too.
    CHECK(f.shown->selected_count() == 5);
    CHECK(f.shown->is_selected("Trip.ORF.xmp"));

    f.press(key(XKB_KEY_z, kCtrl));
    REQUIRE(run_until(f.loop, [&] {
        return listing(f.photos) ==
               Names{"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "notes.txt"};
    }));
}

TEST_CASE("F2 with several: Escape renames nothing, an unchanged name goes to the others") {
    Fixture f;
    nordend::views::NameEditor& editor = f.browser.name_editor();
    f.select({"IMG_1.jpg", "IMG_2.jpg"});
    f.press(key(XKB_KEY_F2));
    f.type("Trip");
    f.press(key(XKB_KEY_Escape));
    CHECK_FALSE(editor.active());
    CHECK(listing(f.photos) ==
          Names{"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "notes.txt"});

    // A click elsewhere or another tab only closes the field.
    f.press(key(XKB_KEY_F2));
    editor.confirm();
    CHECK_FALSE(editor.active());
    f.press(key(XKB_KEY_F2));
    f.browser.new_tab();
    CHECK_FALSE(editor.active());
    f.browser.close_tab(f.browser.active_tab());
    REQUIRE(f.settle());
    CHECK(listing(f.photos) ==
          Names{"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "notes.txt"});

    // Enter: the first keeps its name, the other takes it with a number.
    f.select({"IMG_1.jpg", "IMG_2.jpg"});
    f.press(key(XKB_KEY_F2));
    f.press(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&] { return !editor.active(); }));
    CHECK(listing(f.photos) ==
          Names{"IMG_1 2.jpg", "IMG_1.jpg", "P1.ORF", "P1.ORF.xmp", "notes.txt"});
    f.press(key(XKB_KEY_z, kCtrl));
    REQUIRE(run_until(f.loop, [&] {
        return listing(f.photos) ==
               Names{"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "notes.txt"};
    }));
}

TEST_CASE("F2 with several: numbers taken by entries that stay are skipped") {
    Fixture f;
    nordend::views::NameEditor& editor = f.browser.name_editor();

    // "Trip 1.jpg" stays: its number is skipped.
    std::ofstream{f.photos / "Trip 1.jpg"} << "x";
    REQUIRE(run_until(f.loop, [&] { return f.shown->entries().size() == 6; }));
    f.select({"IMG_1.jpg", "IMG_2.jpg"});
    f.press(key(XKB_KEY_F2));
    f.type("Trip");
    f.press(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&] { return !editor.active(); }));
    CHECK(listing(f.photos) ==
          Names{"P1.ORF", "P1.ORF.xmp", "Trip 1.jpg", "Trip 2.jpg", "Trip 3.jpg", "notes.txt"});
}

TEST_CASE("F2: .tar.gz and the like are one extension, for one entry and several") {
    Fixture f;
    nordend::views::NameEditor& editor = f.browser.name_editor();
    for (const char* name : {"backup.tar.gz", "old.TAR.XZ"}) {
        std::ofstream{f.photos / name} << name;
    }
    REQUIRE(run_until(f.loop, [&] { return f.shown->entries().size() == 7; }));
    f.select({"backup.tar.gz"});
    f.press(key(XKB_KEY_F2));
    REQUIRE(editor.active());
    CHECK(editor.field().selected_text() == "backup");
    f.press(key(XKB_KEY_Escape));

    f.select({"backup.tar.gz", "old.TAR.XZ", "notes.txt"});
    f.press(key(XKB_KEY_F2));
    CHECK(editor.field().text() == "backup");
    f.type("Trip");
    f.press(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&] { return !editor.active(); }));
    CHECK(listing(f.photos) == Names{"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp",
                                     "Trip.TAR.XZ", "Trip.tar.gz", "Trip.txt"});
}

TEST_CASE("F2: a rename's outcome goes to its own field, not to one opened after it") {
    Fixture f;
    nordend::views::NameEditor& editor = f.browser.name_editor();
    f.select({"notes.txt"});
    f.press(key(XKB_KEY_F2));
    f.press(key(XKB_KEY_a, kCtrl));
    f.type("IMG_1.jpg");  // taken: this one fails
    REQUIRE(f.browser.key(key(XKB_KEY_Return), Browser::Clock::now()));
    REQUIRE(editor.busy());
    const std::uint64_t first = editor.session();

    // Opened again meanwhile, as from the menu, and confirmed.
    f.select({"IMG_2.jpg"});
    f.browser.start_rename();
    REQUIRE(editor.active());
    CHECK_FALSE(editor.busy());
    CHECK(editor.field().text() == "IMG_2.jpg");
    REQUIRE(f.browser.key(key(XKB_KEY_NoSymbol, {}, "Trip"), Browser::Clock::now()));
    REQUIRE(f.browser.key(key(XKB_KEY_Return), Browser::Clock::now()));
    REQUIRE(editor.busy());
    editor.finished(first, false);  // the first field's outcome leaves this one waiting
    CHECK(editor.busy());

    REQUIRE(run_until(f.loop, [&] { return !editor.active(); }));
    CHECK(listing(f.photos) == Names{"IMG_1.jpg", "P1.ORF", "P1.ORF.xmp", "Trip.jpg", "notes.txt"});
}

TEST_CASE("rename panel: find and replace as typed, Enter renames, Ctrl+Z undoes") {
    Fixture f;
    f.open({"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp"});
    // P1.ORF stays as it is: its selected sidecar is an item of its own.
    CHECK(f.renamed_to() == Names{"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp"});
    f.type("IMG");
    f.press(key(XKB_KEY_Tab));
    f.type("trip");
    CHECK(f.browser.rename_panel().rules().find == "IMG");
    CHECK(f.browser.rename_panel().rules().replace == "trip");
    CHECK(f.renamed_to() == Names{"trip_1.jpg", "trip_2.jpg", "P1.ORF", "P1.ORF.xmp"});
    CHECK(f.browser.rename_panel().ready());
    f.press(key(XKB_KEY_Return));
    CHECK_FALSE(f.browser.rename_panel().is_open());
    CHECK(listing(f.photos) ==
          Names{"P1.ORF", "P1.ORF.xmp", "notes.txt", "trip_1.jpg", "trip_2.jpg"});

    f.press(key(XKB_KEY_z, kCtrl));
    CHECK(listing(f.photos) ==
          Names{"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "notes.txt"});

    // A photo that gets a new name takes its selected sidecar along.
    f.open({"P1.ORF", "P1.ORF.xmp", "notes.txt"});
    f.press(key(XKB_KEY_a, kCtrl));  // the field's text, all of it
    f.type("P1");
    f.press(key(XKB_KEY_Tab));
    f.press(key(XKB_KEY_a, kCtrl));
    f.type("Lake");
    CHECK(f.renamed_to() == Names{"notes.txt", "Lake.ORF"});  // the view's order
    CHECK(f.browser.rename_panel().plan().items.back().sidecars.size() == 1);
}

TEST_CASE("rename panel: what is in the way keeps Rename off") {
    Fixture f;
    f.open({"IMG_1.jpg", "IMG_2.jpg"});
    f.type("IMG_\\d");
    f.press(key(XKB_KEY_r, kAlt));  // a regular expression
    CHECK(f.browser.rename_panel().rules().regex);
    f.press(key(XKB_KEY_Tab));
    f.type("notes");
    // Both would be "notes.jpg"; Enter does nothing, the card stays.
    CHECK(f.renamed_to() == Names{"notes.jpg", "notes.jpg"});
    CHECK_FALSE(f.browser.rename_panel().ready());
    f.press(key(XKB_KEY_Return));
    CHECK(f.browser.rename_panel().is_open());
    CHECK(listing(f.photos) ==
          Names{"IMG_1.jpg", "IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "notes.txt"});

    // In the whole name, "notes.txt" is taken by a file that stays.
    f.press(key(XKB_KEY_b, kAlt));
    CHECK(f.browser.rename_panel().rules().part == nordend::fs::RenameRules::Part::both);
    for (const auto& item : f.browser.rename_panel().plan().items) {
        CHECK_FALSE(item.problem.empty());
    }
}

TEST_CASE("rename panel: a hidden file's name is in the way too") {
    Fixture f;
    std::ofstream{f.photos / ".trip_1.jpg"} << "hidden";
    REQUIRE(run_until(f.loop, [&f] {
        return std::ranges::any_of(f.shown->model().listing().hidden(),
                                   [](const auto& entry) { return entry.name == ".trip_1.jpg"; });
    }));
    f.open({"IMG_1.jpg", "IMG_2.jpg"});
    f.type("IMG");
    f.press(key(XKB_KEY_Tab));
    f.type(".trip");
    CHECK(f.browser.rename_panel().plan().items.front().problem == ".trip_1.jpg already exists");
    CHECK_FALSE(f.browser.rename_panel().ready());
}

TEST_CASE("rename panel: Enter before the plan arrives renames once it does") {
    Fixture f;
    f.open({"IMG_1.jpg", "IMG_2.jpg"});
    const auto now = Browser::Clock::now();
    f.browser.key(key(XKB_KEY_NoSymbol, {}, "IMG"), now);
    f.browser.key(key(XKB_KEY_Tab), now);
    f.browser.key(key(XKB_KEY_NoSymbol, {}, "trip"), now);
    f.browser.key(key(XKB_KEY_Return), now);
    REQUIRE(run_until(f.loop, [&f] { return !f.browser.rename_panel().is_open(); }));
    REQUIRE(f.settle());
    CHECK(listing(f.photos) ==
          Names{"P1.ORF", "P1.ORF.xmp", "notes.txt", "trip_1.jpg", "trip_2.jpg"});
}

TEST_CASE("rename panel: numbering through a template, numbers checked") {
    Fixture f;
    f.open({"IMG_2.jpg", "notes.txt", "IMG_1.jpg"});
    f.press(key(XKB_KEY_Tab));
    f.press(key(XKB_KEY_Tab));  // to the numbering
    f.type("bug-report_{n}");
    f.press(key(XKB_KEY_Tab));
    f.press(key(XKB_KEY_Tab));
    f.press(key(XKB_KEY_Tab));  // to the digits
    f.type("2");
    // In the view's order, sorted by name.
    CHECK(f.renamed_to() == Names{"bug-report_01.jpg", "bug-report_02.jpg", "bug-report_03.txt"});

    f.type("x");
    CHECK(f.browser.rename_panel().plan().error == "“2x” is not a whole number");
    CHECK_FALSE(f.browser.rename_panel().ready());
    f.press(key(XKB_KEY_BackSpace));
    CHECK(f.browser.rename_panel().ready());

    // The numbers go back to the start when the card is opened again; the rules stay.
    f.press(key(XKB_KEY_Escape));
    f.press(key(XKB_KEY_F2, kShift));
    CHECK(f.browser.rename_panel().rules().numbering == "bug-report_{n}");
    CHECK(f.browser.rename_panel().rules().padding == 2);
}

TEST_CASE("rename panel: drawn, its buttons and fields take clicks") {
    std::unique_ptr<nordend::ui::Offscreen> gl;
    try {
        gl = std::make_unique<nordend::ui::Offscreen>(kWidth, kHeight);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
        return;
    }
    Fixture f;
    nordend::ui::FontSystem fonts;
    nordend::ui::Renderer renderer{fonts};
    nordend::ui::IconSet icons{fonts};
    const auto draw = [&] {
        renderer.begin_frame(kWidth, kHeight, 1.0F, {});
        f.browser.draw(renderer, {0.0F, 0.0F, kWidth, kHeight}, nordend::theme::Palette{}, icons,
                       Browser::Clock::now());
        renderer.end_frame();
    };
    f.open({"IMG_1.jpg", "IMG_2.jpg"});
    f.type("IMG");
    draw();
    const RenamePanel& panel = f.browser.rename_panel();
    CHECK(panel.field().bounds().width > 100.0F);

    // A click in the second field gives it the keyboard.
    float y = 0.0F;
    for (; y < kHeight && !panel.editable_at(500.0F, y); y += 2.0F) {
    }
    for (y += 2.0F; y < kHeight && panel.editable_at(500.0F, y); y += 2.0F) {
    }
    for (; y < kHeight && !panel.editable_at(500.0F, y); y += 2.0F) {
    }
    const auto click = [&](float x, float at) {
        for (const auto kind :
             {nordend::ui::PointerEvent::Kind::motion, nordend::ui::PointerEvent::Kind::press,
              nordend::ui::PointerEvent::Kind::release}) {
            f.browser.pointer({.kind = kind,
                               .x = x,
                               .y = at,
                               .button = nordend::ui::PointerButton::left,
                               .click_count = 1},
                              Browser::Clock::now());
        }
        REQUIRE(f.settle());
        draw();
    };
    click(500.0F, y + 4.0F);
    f.type("trip");
    CHECK(panel.rules().replace == "trip");
    draw();

    // Rename, at the card's bottom right.
    float x = kWidth;
    float bottom = kHeight;
    bool found = false;
    for (bottom = kHeight; bottom > 0.0F && !found; bottom -= 2.0F) {
        for (x = kWidth; x > kWidth / 2.0F && !found; x -= 4.0F) {
            found = panel.clickable_at(x, bottom);
        }
    }
    REQUIRE(found);
    click(x - 8.0F, bottom);
    CHECK_FALSE(panel.is_open());
    CHECK(listing(f.photos) ==
          Names{"P1.ORF", "P1.ORF.xmp", "notes.txt", "trip_1.jpg", "trip_2.jpg"});
}

TEST_CASE("rename panel and F2: a symlink does not take a darktable sidecar along") {
    Fixture f;
    std::filesystem::create_symlink(f.photos / "P1.ORF", f.photos / "link.ORF");
    std::ofstream{f.photos / "link.ORF.xmp"} << "xmp";
    REQUIRE(run_until(f.loop, [&f] {
        const auto& entries = f.shown->entries();
        return std::ranges::any_of(entries, [](const auto& e) { return e.name == "link.ORF"; }) &&
               std::ranges::any_of(entries, [](const auto& e) { return e.name == "link.ORF.xmp"; });
    }));

    // Batch rename: link.ORF.xmp is its own row, not a sidecar of link.ORF.
    f.open({"link.ORF", "link.ORF.xmp"});
    f.type("link");
    f.press(key(XKB_KEY_Tab));
    f.type("shot");
    CHECK(f.renamed_to() == Names{"shot.ORF", "shot.ORF.xmp"});
    CHECK(f.browser.rename_panel().plan().items.front().sidecars.empty());
    f.press(key(XKB_KEY_Escape));

    // F2 on the symlink alone leaves link.ORF.xmp where it is, matching rename_batch().
    f.select({"link.ORF", "IMG_1.jpg"});
    f.press(key(XKB_KEY_F2));
    f.type("Trip");
    f.press(key(XKB_KEY_Return));
    REQUIRE(run_until(f.loop, [&f] { return !f.browser.name_editor().active(); }));
    REQUIRE(run_until(f.loop, [&f] {
        return std::ranges::any_of(f.shown->entries(),
                                   [](const auto& e) { return e.name == "Trip.ORF"; });
    }));
    CHECK(listing(f.photos) == Names{"IMG_2.jpg", "P1.ORF", "P1.ORF.xmp", "Trip.ORF", "Trip.jpg",
                                     "link.ORF.xmp", "notes.txt"});
}
