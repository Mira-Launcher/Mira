#include <doctest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "library/ArchiveExtractor.h"
#include "library/Detector.h"
#include "library/FoundArchives.h"
#include "runner/Exec.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

TEST_CASE("archive names: supported formats, split volumes and stems") {
  for (const char* name :
       {"Game.zip", "Game.tar.gz", "Game.tar.xz", "Game.tar.bz2", "Game.tgz", "Game.tar",
        "Game.rar", "Game.7z", "GAME.ZIP", "Game.part1.rar", "Game.part01.rar", "Game.7z.001"}) {
    CHECK_MESSAGE(library::LooksLikeArchive(name), name);
  }
  for (const char* name : {"Game.exe", "Game", "Game.part2.rar", "Game.r00", "Game.7z.002"}) {
    CHECK_MESSAGE(!library::LooksLikeArchive(name), name);
  }
  CHECK(library::IsLaterVolume("Game.part2.rar"));
  CHECK(library::IsLaterVolume("Game.r01"));
  CHECK_FALSE(library::IsLaterVolume("Game.part1.rar"));

  CHECK(library::StemWithoutArchiveExtension("My.Game.Deluxe.Edition.zip") ==
        "My.Game.Deluxe.Edition");
  CHECK(library::StemWithoutArchiveExtension("My.Game.tar.gz") == "My.Game");
  CHECK(library::StemWithoutArchiveExtension("Game.part01.rar") == "Game");
  CHECK(library::StemWithoutArchiveExtension("Game.7z.001") == "Game");

  const fs::path dir = test::TempDir("archive-volumes");
  for (const char* name : {"Game.part1.rar", "Game.part2.rar", "Game.part3.rar", "Other.part2.rar"})
    test::Touch(dir / name);
  CHECK(library::VolumesOf(dir / "Game.part1.rar").size() == 3);
  CHECK(library::FirstVolumeOf(dir / "Game.part3.rar") == dir / "Game.part1.rar");
  CHECK_FALSE(library::FirstVolumeOf(dir / "Other.part2.rar").has_value());

  // A split zip is its .zip and .zNN parts; a ROM named like a part beside a lone .zip isn't one.
  for (const char* name : {"Split.zip", "Split.z01", "Split.z02", "Rom.zip", "Rom.z64"})
    test::Touch(dir / name);
  CHECK(library::VolumesOf(dir / "Split.zip").size() == 3);
  CHECK(library::VolumesOf(dir / "Rom.zip").size() == 1);
}

TEST_CASE(
    "ExtractFound only moves a fully extracted archive into place, and never over a folder; a file "
    "being written is seen") {
  const fs::path dir = test::TempDir("archive-extract");
  test::Touch(dir / "src" / "Game.exe", std::string(200000, 'x'));
  const fs::path archive = dir / "Game.tar.gz";
  REQUIRE(
      std::system(("tar -C " + (dir / "src").string() + " -czf " + archive.string() + " Game.exe")
                      .c_str()) == 0);
  test::TestEnv env("archive-extract-state");
  const auto extract = [&](const fs::path& path, bool delete_archive) {
    return library::ExtractFound(
        env.config, {.path = path, .root = dir, .drop = false, .taken_by = {}, .outputs = {}},
        {.password = {},
         .choices = {.name = "Chosen", .exe_path = "Game.exe"},
         .delete_archive = delete_archive},
        {});
  };

  // A truncated copy fails, leaves no folder behind and keeps the archive.
  const fs::path truncated = dir / "Broken.tar.gz";
  fs::copy_file(archive, truncated);
  fs::resize_file(truncated, fs::file_size(archive) / 2);
  {  // AnyOpenForWriting sees a file still being written
    std::ofstream writing(truncated, std::ios::binary | std::ios::app);
    writing << std::flush;
    CHECK(library::AnyOpenForWriting({truncated}));
  }
  CHECK_FALSE(library::AnyOpenForWriting({truncated}));
  CHECK_FALSE(extract(truncated, true).has_value());
  CHECK_FALSE(fs::exists(dir / "Broken"));
  CHECK_FALSE(fs::exists(dir / (std::string(library::kExtractingPrefix) + "Broken.tar.gz")));
  CHECK(fs::exists(truncated));

  // A folder already there keeps its files; the archive goes beside it, set up as chosen.
  test::Touch(dir / "Game" / "Game.exe", "the installed game");
  CHECK(extract(archive, false).value() == dir / "Game (2)");
  CHECK(fs::file_size(dir / "Game" / "Game.exe") == 18);
  CHECK(fs::file_size(dir / "Game (2)" / "Game.exe") == 200000);
  CHECK(fs::exists(archive));
  CHECK(library::TakeConfirmed(dir / "Game (2)")->name == "Chosen");
  REQUIRE(extract(archive, true).has_value());
  CHECK_FALSE(fs::exists(archive));

  // An archive holding one folder gives that folder, and the program picked inside it still starts.
  test::Touch(dir / "src" / "Celeste" / "Celeste.exe", "game");
  const fs::path wrapped = dir / "Celeste.tar.gz";
  REQUIRE(
      std::system(("tar -C " + (dir / "src").string() + " -czf " + wrapped.string() + " Celeste")
                      .c_str()) == 0);
  const auto lifted = library::ExtractFound(
      env.config, {.path = wrapped, .root = dir, .drop = false, .taken_by = {}, .outputs = {}},
      {.password = {},
       .choices = {.name = "Celeste", .exe_path = "Celeste/Celeste.exe"},
       .delete_archive = false},
      {});
  REQUIRE(lifted.has_value());
  CHECK(*lifted == dir / "Celeste");
  CHECK(fs::exists(dir / "Celeste" / "Celeste.exe"));
  CHECK_FALSE(fs::exists(dir / "Celeste" / "Celeste"));
  CHECK(library::TakeConfirmed(dir / "Celeste")->exe_path == "Celeste.exe");
}

TEST_CASE("An archive's listing gives its files, and what could start it") {
  const fs::path dir = test::TempDir("archive-list");
  test::Touch(dir / "src" / "Hades" / "Hades.exe", "game");
  test::Touch(dir / "src" / "Hades" / "_CommonRedist" / "vc.exe", "redist");
  test::Touch(dir / "src" / "Hades" / "data.pak", "data");
  // "tar" in a name makes no tarball.
  const fs::path archive = dir / "Star.tarot.zip";
  REQUIRE(std::system(("cd " + (dir / "src").string() + " && 7z a -bso0 " + archive.string() +
                       " Hades > /dev/null")
                          .c_str()) == 0);
  const auto listing = library::ListArchive(archive, {});
  REQUIRE(listing.has_value());
  CHECK(listing->password == std::string());
  REQUIRE(listing->entries.size() == 3);
  std::vector<library::Detector::ListedFile> files;
  for (const library::ArchiveEntry& entry : listing->entries) files.push_back({entry.path});
  test::TestEnv env("archive-list-state");
  const auto found =
      library::Detector(library::SettingsFromConfig(env.config)).DetectListed(files, "Hades");
  REQUIRE(found.candidates.size() == 1);
  CHECK(found.candidates[0].rel_path == "Hades/Hades.exe");
  CHECK(std::ranges::contains(library::OutputsOf(archive), dir / "Hades"));
}

TEST_CASE("A folder or archive still downloading isn't taken as finished") {
  const fs::path dir = test::TempDir("still-downloading");
  test::Touch(dir / "Game" / "Game.part01.rar.part");
  CHECK(library::StillDownloading(dir / "Game"));
  test::Touch(dir / "Game.zip");
  test::Touch(dir / "Game.zip.aria2");
  CHECK(library::StillDownloading(dir / "Game.zip"));

  // A split set lists whole only once its last volume is there.
  test::Touch(dir / "Split" / "src" / "a.bin", std::string(300000, 'x'));
  REQUIRE(std::system(("cd '" + (dir / "Split").string() +
                       "' && 7z a -mx0 -v100k Game.7z src > /dev/null && rm -r src")
                          .c_str()) == 0);
  CHECK_FALSE(library::StillDownloading(dir / "Split"));
  const fs::path last = library::VolumesOf(dir / "Split" / "Game.7z.001").back();
  fs::rename(last, dir / "held");
  CHECK(library::StillDownloading(dir / "Split"));

  // What 7-Zip prints stays in the log; the error says why in a few words.
  const Error error = runner::ArchiveError("/x/gta-6.zip", "7-Zip 26.06\nERRORS:\nHeaders Error\n");
  CHECK(error.message == "Couldn't open gta-6.zip: it's incomplete or damaged.");
  CHECK(error.message.find("7-Zip") == std::string::npos);
}
