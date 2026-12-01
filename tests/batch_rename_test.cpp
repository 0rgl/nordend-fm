#include "nordend/fs/batch_rename.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/file.hpp"
#include "temp_dir.hpp"

using nordend::fs::BatchRenamed;
using nordend::fs::NameChange;
using nordend::fs::NamePattern;
using nordend::fs::plan_renames;
using nordend::fs::rename_batch;
using nordend::fs::RenameItem;
using nordend::fs::RenamePlan;
using nordend::fs::RenameRules;
using nordend::test::TempDir;
namespace stdfs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

std::string replaced(std::string_view pattern, NamePattern::Options options, std::string_view text,
                     std::string_view replacement) {
    const NamePattern compiled = NamePattern::compile(pattern, options);
    REQUIRE(compiled.error().empty());
    const NamePattern::Replaced result = compiled.replace(text, replacement);
    CHECK(result.problem.empty());
    return result.text;
}

std::vector<RenameItem> files(const Names& names) {
    std::vector<RenameItem> items;
    for (const std::string& name : names) {
        items.push_back({.name = name, .folder = false});
    }
    return items;
}

// from -> to of each planned item.
std::vector<std::pair<std::string, std::string>> renames(const RenamePlan& plan) {
    std::vector<std::pair<std::string, std::string>> pairs;
    pairs.reserve(plan.items.size());
    for (const nordend::fs::PlannedRename& item : plan.items) {
        pairs.emplace_back(item.from, item.to);
    }
    return pairs;
}

Names problems(const RenamePlan& plan) {
    Names found;
    for (const nordend::fs::PlannedRename& item : plan.items) {
        found.push_back(item.problem);
    }
    return found;
}

Names listing(const stdfs::path& directory) {
    Names names;
    for (const stdfs::directory_entry& entry : stdfs::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

// Files in directory, each holding its own name.
void make(const stdfs::path& directory, const Names& names) {
    for (const std::string& name : names) {
        std::ofstream{directory / name} << name;
    }
}

std::string contents(const stdfs::path& file) { return nordend::core::read_text_file(file).text; }

}  // namespace

TEST_CASE("NamePattern: plain text is taken as it is, in the pattern and the replacement") {
    CHECK(replaced("IMG", {}, "IMG_1 IMG_2", "trip") == "trip_1 trip_2");
    CHECK(replaced("a.b", {}, "axb a.b", "($1)") == "axb ($1)");
    CHECK(replaced("img", {.regex = false, .ignore_case = true}, "IMG_1", "x") == "x_1");
    CHECK(replaced("żółw", {.regex = false, .ignore_case = true}, "ŻÓŁW.jpg", "żaba") ==
          "żaba.jpg");
    CHECK(replaced("img", {}, "IMG_1", "x") == "IMG_1");
    CHECK(NamePattern::compile("", {}).replace("same", "x").text == "same");
}

TEST_CASE("NamePattern: a regular expression with groups") {
    const NamePattern::Options regex{.regex = true, .ignore_case = false};
    CHECK(replaced(R"(^Screenshot_(\d{8})_(\d{6})$)", regex, "Screenshot_20261115_143012",
                   "$2-$1") == "143012-20261115");
    CHECK(replaced(R"((?<day>\d+)\.(?<month>\d+))", regex, "on 15.11", "${month}/${day}") ==
          "on 11/15");
    CHECK(replaced(R"( \(\d+\)$)", regex, "report (1)", "") == "report");
    CHECK(replaced(" ", regex, "a b c", "_") == "a_b_c");
    CHECK(replaced("x", regex, "x", "$$5") == "$5");
    CHECK(replaced(R"(\w+)", regex, "zażółć", "[$0]") == "[zażółć]");      // Unicode's \w
    CHECK(replaced(R"((IMG)?_(\d+))", regex, "_0001", "$1$2") == "0001");  // unset: nothing
}

TEST_CASE("NamePattern: what cannot be used says why") {
    CHECK(NamePattern::compile("ż(", {.regex = true, .ignore_case = false})
              .error()
              .starts_with("The pattern is not valid at character 3: "));
    CHECK(NamePattern::compile("(", {}).error().empty());  // plain text
    CHECK(NamePattern::compile(std::string(NamePattern::kMaxLength + 1, 'a'), {}).error() ==
          "The pattern is too long (1000 bytes at most)");
    const NamePattern pattern = NamePattern::compile("(a)", {.regex = true, .ignore_case = false});
    CHECK_FALSE(pattern.replace("a", "$9").problem.empty());
}

TEST_CASE("NamePattern: a pattern that would backtrack for ages gives up on the name") {
    const NamePattern pattern =
        NamePattern::compile("(a+)+$", {.regex = true, .ignore_case = false});
    const auto start = std::chrono::steady_clock::now();
    const NamePattern::Replaced result = pattern.replace(std::string(250, 'a') + "!", "b");
    CHECK(result.problem == "The pattern takes too long on this name");
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{1});
}

TEST_CASE("NamePattern: names that are not valid UTF-8 are searched too") {
    CHECK(replaced("caf", {}, "caf\xe9.txt", "bar") == "bar\xe9.txt");
    CHECK(replaced("t$", {.regex = true, .ignore_case = false}, "caf\xe9.txt", "T") ==
          "caf\xe9.txT");
}

TEST_CASE("plan_renames: numbers in the items' order, the extension kept") {
    const Names names{"Screenshot_20261115_143140.png", "Screenshot_20261115_143012.png", "notes"};
    RenameRules rules;
    rules.numbering = "bug-report_{n}";
    rules.padding = 2;
    const RenamePlan plan = plan_renames(files(names), rules, names);
    CHECK(plan.ready());
    CHECK(renames(plan) == std::vector<std::pair<std::string, std::string>>{
                               {"Screenshot_20261115_143140.png", "bug-report_01.png"},
                               {"Screenshot_20261115_143012.png", "bug-report_02.png"},
                               {"notes", "bug-report_03"}});

    rules.numbering = "{name} {n}";
    rules.padding = 0;
    rules.start = 10;
    rules.step = -5;
    CHECK(renames(plan_renames(files({"a.txt", "b.txt", "c.txt"}), rules, names)) ==
          std::vector<std::pair<std::string, std::string>>{
              {"a.txt", "a 10.txt"}, {"b.txt", "b 5.txt"}, {"c.txt", "c 0.txt"}});
}

TEST_CASE("plan_renames: the name, the extension or both; a folder's name is whole") {
    const std::vector<RenameItem> items{{.name = "photo.jpeg", .folder = false},
                                        {.name = "README", .folder = false},
                                        {.name = "trip.jpeg", .folder = true}};
    const Names entries{"photo.jpeg", "README", "trip.jpeg"};
    RenameRules rules;
    rules.find = "jpeg";
    rules.replace = "jpg";
    rules.part = RenameRules::Part::extension;
    CHECK(renames(plan_renames(items, rules, entries)) ==
          std::vector<std::pair<std::string, std::string>>{
              {"photo.jpeg", "photo.jpg"}, {"README", "README"}, {"trip.jpeg", "trip.jpeg"}});
    rules.part = RenameRules::Part::name;
    CHECK(renames(plan_renames(items, rules, entries)) ==
          std::vector<std::pair<std::string, std::string>>{
              {"photo.jpeg", "photo.jpeg"}, {"README", "README"}, {"trip.jpeg", "trip.jpg"}});
    rules.find = "o";
    rules.replace = "0";
    rules.part = RenameRules::Part::both;
    CHECK(plan_renames(items, rules, entries).items.front().to == "ph0t0.jpeg");
    rules.find = "jpeg";
    rules.replace = "";
    rules.part = RenameRules::Part::extension;
    CHECK(plan_renames(items, rules, entries).items.front().to == "photo");
}

TEST_CASE("plan_renames: conflicts are shown before anything moves") {
    const Names entries{"a.txt", "b.txt", "c.txt", "kept.txt"};
    RenameRules rules;
    rules.regex = true;

    rules.find = "^[ab]$";  // a and b would share a name
    rules.replace = "new";
    RenamePlan plan = plan_renames(files({"a.txt", "b.txt"}), rules, entries);
    CHECK_FALSE(plan.ready());
    CHECK(problems(plan) ==
          Names{"Another item would get this name", "Another item would get this name"});

    rules.replace = "c";
    plan = plan_renames(files({"a.txt"}), rules, entries);
    CHECK(problems(plan) == Names{"c.txt already exists"});

    rules.find = ".*";  // the whole name emptied
    rules.replace = "";
    rules.part = RenameRules::Part::both;
    plan = plan_renames(files({"a.txt"}), rules, entries);
    CHECK(problems(plan) == Names{"A name cannot be empty"});
    rules.replace = "x/y";
    CHECK(problems(plan_renames(files({"a.txt"}), rules, entries)) ==
          Names{"A name cannot contain /"});

    // Nothing changes: nothing to apply, and no problem.
    rules.find = "zzz";
    plan = plan_renames(files({"a.txt"}), rules, entries);
    CHECK_FALSE(plan.ready());
    CHECK(problems(plan) == Names{""});

    rules.find = "(";
    plan = plan_renames(files({"a.txt"}), rules, entries);
    CHECK_FALSE(plan.error.empty());
    CHECK(plan.items.empty());
    CHECK_FALSE(plan.ready());
}

TEST_CASE("plan_renames: swaps and chains are fine, an entry that stays is not") {
    // 1 -> 0 while 0 -> 1: each name is freed by the other.
    RenameRules swap;
    swap.numbering = "{n}";
    swap.start = 0;
    RenamePlan plan = plan_renames(files({"1", "0"}), swap, Names{"0", "1"});
    CHECK(plan.ready());
    CHECK(renames(plan) ==
          std::vector<std::pair<std::string, std::string>>{{"1", "0"}, {"0", "1"}});

    // 1 -> 2 while 2 -> 3: 2 is freed in time.
    RenameRules next;
    next.numbering = "{n}";
    next.start = 2;
    plan = plan_renames(files({"1", "2"}), next, Names{"1", "2"});  // 1 -> 2, 2 -> 3
    CHECK(plan.ready());

    // a -> b while b stays, or b is not renamed at all.
    RenameRules onto;
    onto.regex = true;
    onto.find = "^a$";
    onto.replace = "b";
    plan = plan_renames(files({"a", "b"}), onto, Names{"a", "b"});
    CHECK(problems(plan) == Names{"b already exists", ""});

    // 1 -> 2 while 2 -> 3, but 3 stays: 2 is not freed after all.
    plan = plan_renames(files({"1", "2"}), next, Names{"1", "2", "3"});
    CHECK(problems(plan) == Names{"2 already exists", "3 already exists"});
    plan = plan_renames(files({"a"}), onto, Names{"a", "b"});
    CHECK(problems(plan) == Names{"b already exists"});
}

TEST_CASE("plan_renames: numbering keeps the extension the replacement left") {
    const Names entries{"photo.jpg"};
    RenameRules rules;
    rules.find = "photo";
    rules.numbering = "img{n}";
    CHECK(plan_renames(files(entries), rules, entries).items.front().to == "img1.jpg");
    rules.find = "jpg";
    rules.replace = "tar.gz";
    rules.part = RenameRules::Part::extension;
    rules.numbering = "{name} {n}";
    CHECK(plan_renames(files(entries), rules, entries).items.front().to == "photo 1.tar.gz");

    // Only the extension left: the file would be hidden.
    rules.find = "IMG_0001";
    rules.replace = "";
    rules.part = RenameRules::Part::name;
    rules.numbering.clear();
    CHECK(problems(plan_renames(files({"IMG_0001.jpg"}), rules, Names{"IMG_0001.jpg"})) ==
          Names{"A name cannot be empty"});
}

TEST_CASE("plan_renames: darktable sidecars follow their photo, also when selected") {
    const Names entries{"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "P2.ORF", "Lake.ORF.xmp"};
    RenameRules rules;
    rules.find = "P";
    rules.replace = "Lake";
    rules.regex = false;
    const RenamePlan plan = plan_renames(files({"P1.ORF", "P1.ORF.xmp"}), rules, entries);
    REQUIRE(plan.items.size() == 1);  // the selected sidecar follows instead
    CHECK(plan.items.front().to == "Lake1.ORF");
    CHECK(plan.items.front().sidecars ==
          std::vector<std::pair<std::string, std::string>>{{"P1.ORF.xmp", "Lake1.ORF.xmp"},
                                                           {"P1_01.ORF.xmp", "Lake1_01.ORF.xmp"}});
    CHECK(plan.ready());

    // A sidecar's new name taken by another file: the photo cannot go.
    rules.find = "P2";
    rules.replace = "Lake";
    const Names with_sidecar{"P2.ORF", "P2.ORF.xmp", "Lake.ORF.xmp"};
    CHECK(problems(plan_renames(files({"P2.ORF"}), rules, with_sidecar)) ==
          Names{"Lake.ORF.xmp already exists"});

    // A photo that stays: its selected sidecar is renamed on its own.
    rules.find = "xmp";
    rules.replace = "XMP";
    rules.part = RenameRules::Part::extension;
    CHECK(renames(plan_renames(files({"P1.ORF", "P1.ORF.xmp"}), rules, entries)) ==
          std::vector<std::pair<std::string, std::string>>{{"P1.ORF", "P1.ORF"},
                                                           {"P1.ORF.xmp", "P1.ORF.XMP"}});
}

TEST_CASE("rename_batch: swaps and chains, in any order") {
    const TempDir dir;
    make(dir.path, {"a", "b", "1", "2"});
    const std::vector<NameChange> changes{{.from = "a", .to = "b"},
                                          {.from = "b", .to = "a"},
                                          {.from = "1", .to = "2"},
                                          {.from = "2", .to = "3"}};
    const BatchRenamed result = rename_batch(dir.path, changes);
    CHECK(result.problem.empty());
    CHECK(result.renamed == changes);
    CHECK(listing(dir.path) == Names{"2", "3", "a", "b"});
    CHECK(contents(dir.path / "a") == "b");
    CHECK(contents(dir.path / "b") == "a");
    CHECK(contents(dir.path / "3") == "2");
    CHECK(contents(dir.path / "2") == "1");
}

TEST_CASE("rename_batch: darktable sidecars follow a file, not a folder") {
    const TempDir dir;
    make(dir.path, {"P1.ORF", "P1.ORF.xmp", "P1_01.ORF.xmp", "P2.ORF"});
    stdfs::create_directory(dir.path / "Trip");
    make(dir.path, {"Trip.xmp"});
    const BatchRenamed result =
        rename_batch(dir.path, std::vector<NameChange>{{.from = "P1.ORF", .to = "Lake.ORF"},
                                                       {.from = "Trip", .to = "Lake"},
                                                       {.from = "P2.ORF", .to = "P2.ORF"}});
    CHECK(result.problem.empty());
    CHECK(result.sidecars == 2);
    CHECK(result.renamed.size() == 2);  // the one that stays is no change
    CHECK(listing(dir.path) ==
          Names{"Lake", "Lake.ORF", "Lake.ORF.xmp", "Lake_01.ORF.xmp", "P2.ORF", "Trip.xmp"});
}

TEST_CASE("rename_batch: a step that fails puts everything back") {
    const TempDir dir;
    make(dir.path, {"x", "a", "c", "P.ORF", "P.ORF.xmp"});
    // x and P (with its sidecar) get their new names first; c is taken since the plan.
    BatchRenamed result =
        rename_batch(dir.path, std::vector<NameChange>{{.from = "x", .to = "y"},
                                                       {.from = "P.ORF", .to = "Q.ORF"},
                                                       {.from = "a", .to = "c"}});
    CHECK(result.problem == "c already exists");
    CHECK(result.renamed.empty());
    CHECK(result.sidecars == 0);
    CHECK(result.stranded.empty());
    CHECK(listing(dir.path) == Names{"P.ORF", "P.ORF.xmp", "a", "c", "x"});
    CHECK(contents(dir.path / "x") == "x");
    CHECK(contents(dir.path / "c") == "c");

    // Gone since the plan: nothing moves either.
    result = rename_batch(
        dir.path, std::vector<NameChange>{{.from = "x", .to = "y"}, {.from = "gone", .to = "z"}});
    CHECK(result.problem.starts_with("Cannot rename gone: "));
    CHECK(listing(dir.path) == Names{"P.ORF", "P.ORF.xmp", "a", "c", "x"});
}

TEST_CASE("rename_batch: only names of the folder's own entries") {
    const TempDir dir;
    stdfs::create_directory(dir.path / "inner");
    make(dir.path / "inner", {"a"});
    make(dir.path, {"b"});
    for (const NameChange& change :
         {NameChange{.from = "b", .to = "../b"}, NameChange{.from = "inner/a", .to = "a"},
          NameChange{.from = "b", .to = ".."}, NameChange{.from = "b", .to = ""}}) {
        const BatchRenamed result =
            rename_batch(dir.path / "inner", std::vector<NameChange>{change});
        CHECK_FALSE(result.problem.empty());
        CHECK(result.renamed.empty());
    }
    CHECK(rename_batch(dir.path,
                       std::vector<NameChange>{{.from = "b", .to = "c"}, {.from = "b", .to = "d"}})
              .renamed.empty());
    CHECK(listing(dir.path) == Names{"b", "inner"});
    CHECK(listing(dir.path / "inner") == Names{"a"});
}

TEST_CASE("rename_batch: a long chain goes from its end") {
    const TempDir dir;
    std::vector<NameChange> changes;
    for (int i = 1; i <= 200; ++i) {
        make(dir.path, {std::to_string(i)});
        changes.push_back({.from = std::to_string(i), .to = std::to_string(i + 1)});
    }
    const BatchRenamed result = rename_batch(dir.path, changes);
    CHECK(result.problem.empty());
    CHECK(result.renamed.size() == 200);
    CHECK_FALSE(stdfs::exists(dir.path / "1"));
    CHECK(contents(dir.path / "2") == "1");
    CHECK(contents(dir.path / "201") == "200");
    CHECK(listing(dir.path).size() == 200);
}

TEST_CASE("rename_batch: a folder whose names cannot be read moves nothing") {
    if (geteuid() == 0) {
        return;  // root reads it all the same
    }
    const TempDir dir;
    const stdfs::path locked = dir.path / "locked";
    stdfs::create_directory(locked);
    make(locked, {"P.ORF", "P.ORF.xmp"});
    stdfs::permissions(locked, stdfs::perms::owner_write | stdfs::perms::owner_exec);
    const BatchRenamed result =
        rename_batch(locked, std::vector<NameChange>{{.from = "P.ORF", .to = "Q.ORF"}});
    stdfs::permissions(locked, stdfs::perms::owner_all);
    CHECK(result.problem.starts_with("Cannot rename in locked: "));
    CHECK(listing(locked) == Names{"P.ORF", "P.ORF.xmp"});
}

TEST_CASE("rename_batch: two changes wanting one name move nothing") {
    const TempDir dir;
    make(dir.path, {"a", "b"});
    const BatchRenamed result = rename_batch(
        dir.path, std::vector<NameChange>{{.from = "a", .to = "c"}, {.from = "b", .to = "c"}});
    CHECK(result.problem == "c already exists");
    CHECK(listing(dir.path) == Names{"a", "b"});
}

TEST_CASE("rename_batch: a change of case alone, also where case does not count") {
    // Where case does not count (FAT, exFAT, casefold), "b.jpg" finds "b.JPG" itself: the change
    // goes through a hidden name.
    const TempDir dir;
    make(dir.path, {"b.JPG", "x"});
    BatchRenamed result = rename_batch(
        dir.path,
        std::vector<NameChange>{{.from = "x", .to = "y"}, {.from = "b.JPG", .to = "b.jpg"}});
    CHECK(result.problem.empty());
    CHECK(listing(dir.path) == Names{"b.jpg", "y"});

    // Where case counts, two hard links are two entries: the name is taken, nothing moves.
    std::error_code linked;
    stdfs::create_hard_link(dir.path / "b.jpg", dir.path / "b.JPG", linked);
    if (!linked) {
        result = rename_batch(dir.path, std::vector<NameChange>{{.from = "y", .to = "z"},
                                                                {.from = "b.jpg", .to = "b.JPG"}});
        CHECK(result.problem == "b.JPG already exists");
        CHECK(result.stranded.empty());
        CHECK(listing(dir.path) == Names{"b.JPG", "b.jpg", "y"});
    }
}
