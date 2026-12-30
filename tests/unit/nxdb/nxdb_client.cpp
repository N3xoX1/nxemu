// NXDB client: update (signature, ETag-less refetch, rollback refused), mod install and the refusal to replace a
// changed or foreign folder, against a database built and signed by the nxdb repository's tools.
//   nxdb_client <dist> <older dist> <public key hex> <work dir> [network]
// "network" also installs a real external archive over HTTPS (Undertale FR, 45 MB).
#include <nxemu-core/nxdb/nxdb_client.h>
#include <nxemu-core/nxdb/nxdb_zip.h>
#include <cstdio>
#include <fstream>

namespace
{
int g_failures = 0;

void Check(bool ok, const char * what, std::string & detail)
{
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : ": ", detail.c_str());
    g_failures += ok ? 0 : 1;
    detail.clear();
}

void Check(bool ok, const char * what, const std::string & detail = {})
{
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : ": ", detail.c_str());
    g_failures += ok ? 0 : 1;
}

std::string FileUrl(const std::filesystem::path & path)
{
    const auto text = std::filesystem::absolute(path).generic_u8string();
    return "file:///" + std::string(text.begin(), text.end()) + "/";
}
}

int main(int argc, char ** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0); // every result is out before a crash
    if (argc < 5)
    {
        std::printf("usage: nxdb_client <dist> <older dist> <public key hex> <work dir> [network]\n");
        return 2;
    }
    const std::filesystem::path dist = argv[1], older = argv[2], work = argv[4];
    Nxdb::Sha256 key, wrong = {};
    Check(Nxdb::FromHex(argv[3], key), "public key");
    wrong[0] = 1;
    std::error_code ec;
    std::filesystem::remove_all(work, ec);
    const std::filesystem::path data = work / "user", load = data / "load";
    constexpr uint64_t totk = 0x0100F2C0115B6000, undertale = 0x010080B00AD66000;
    std::string error;

    {
        Nxdb::Client client(data, load, FileUrl(dist), wrong);
        Check(client.Update(error) == Nxdb::UpdateResult::Refused, "wrong key refused", error);
        Check(!client.Current(), "nothing kept after a refusal");
    }
    {
        Nxdb::Client client(data, load, FileUrl(dist), {});
        Check(client.Update(error) == Nxdb::UpdateResult::Refused, "no key refused", error);
    }

    Nxdb::Client client(data, load, FileUrl(dist), key);
    Check(!client.LoadLocal(error), "no local copy at first", error);
    error.clear();
    Check(client.Update(error) == Nxdb::UpdateResult::Updated, "first update", error);
    Check(client.Revision() == 5, "revision 5");
    Check(client.Update(error) == Nxdb::UpdateResult::UpToDate, "second update: same core", error);
    const auto db = client.Current();
    const Nxdb::Game * game = db ? db->Find(totk) : nullptr;
    Check(game != nullptr && game->name == "The Legend of Zelda Tears of the Kingdom", "TOTK record");
    const Nxdb::Mod * fps = game != nullptr && !game->mods.empty() ? &game->mods[0] : nullptr;
    Check(fps != nullptr && fps->name == "Dynamic FPS" && fps->kind == Nxdb::Kind::Patch && !fps->enabledByDefault, "Dynamic FPS entry");
    Check(fps != nullptr && fps->license == "MIT" && fps->author.find("N3xoX1") != std::string::npos, "Dynamic FPS license and author");
    Check(fps != nullptr && fps->builds.size() == 3 && fps->params.size() == 1 && fps->params[0].values.size() == 3 && fps->params[0].live,
          "Dynamic FPS builds and parameter");
    const Nxdb::Game * ut = db ? db->Find(undertale) : nullptr;
    Check(ut != nullptr && ut->external.size() == 1 && ut->external[0].kind == Nxdb::Kind::Translation && ut->external[0].languages == std::vector<std::string>{"fr"},
          "Undertale translation entry");
    const Nxdb::Game * mk8 = db ? db->Find(0x0100152000022000) : nullptr;
    Check(mk8 != nullptr && mk8->shaders.size() == 1 && mk8->shaders[0].versions == std::vector<std::string>{"4.0.1"}, "MK8 shader pack entry");
    {
        // The pack covering the version, else the newest below it, else the oldest above it.
        Nxdb::Game packs;
        for (std::vector<std::string> versions : {std::vector<std::string>{"1.0.0", "1.1.0"}, {"1.2.1"}, {"1.4.3", "1.4.2"}})
        {
            Nxdb::ShaderPack pack;
            pack.versions = versions;
            pack.nxshader.url = "https://example.invalid/" + versions[0];
            packs.shaders.push_back(pack);
        }
        auto pick = [&](const char * version) {
            const Nxdb::ShaderPack * p = Nxdb::Client::PickShaderPack(packs, version);
            return p == nullptr ? std::string() : p->versions[0];
        };
        Check(pick("1.1.0") == "1.0.0", "pack covering a second version", pick("1.1.0"));
        Check(pick("1.4.2") == "1.4.3", "exact version wins", pick("1.4.2"));
        Check(pick("1.3.0") == "1.2.1", "nearest older version", pick("1.3.0"));
        Check(pick("1.10.0") == "1.4.3", "numeric compare (1.10 > 1.4)", pick("1.10.0"));
        Check(pick("0.9.0") == "1.0.0", "oldest newer version when none is older", pick("0.9.0"));
    }
    if (mk8 != nullptr && !mk8->shaders.empty())
    {
        Check(Nxdb::Client::ShaderPackFileName(mk8->title, mk8->shaders[0]) == "0100152000022000-cd9f6b2110f6.nxshader", "shader pack file name",
              Nxdb::Client::ShaderPackFileName(mk8->title, mk8->shaders[0]));
    }

    {
        Nxdb::Client reopened(data, load, FileUrl(dist), key);
        Check(reopened.LoadLocal(error) && reopened.Revision() == 5, "local copy reloads", error);
        Nxdb::Client rollback(data, load, FileUrl(older), key);
        rollback.LoadLocal(error);
        Check(rollback.Update(error) == Nxdb::UpdateResult::Refused && rollback.Revision() == 5, "older revision refused", error);
    }
    {
        // A local copy changed on disk is refused on the next start.
        std::filesystem::copy_file(data / "nxdb" / "manifest.json", work / "manifest.bak", ec);
        std::ofstream(data / "nxdb" / "manifest.json", std::ios::app) << " ";
        Nxdb::Client tampered(data, load, FileUrl(dist), key);
        Check(!tampered.LoadLocal(error), "edited local manifest refused", error);
        std::filesystem::copy_file(work / "manifest.bak", data / "nxdb" / "manifest.json", std::filesystem::copy_options::overwrite_existing, ec);
    }

    if (fps != nullptr)
    {
        uint64_t last = 0;
        Check(client.StateOf(totk, fps->name, fps->payload) == Nxdb::InstallState::None, "not installed yet");
        Check(client.InstallMod(totk, *fps, [&](uint64_t done, uint64_t) { last = done; return true; }, error), "install Dynamic FPS", error);
        Check(last == fps->payloadSize, "progress reaches the payload size");
        const auto folder = load / "0100F2C0115B6000" / "Dynamic FPS";
        Check(std::filesystem::exists(folder / "mod.json") && std::filesystem::exists(folder / "exefs"), "files in the load folder");
        Check(client.StateOf(totk, fps->name, fps->payload) == Nxdb::InstallState::Installed, "state installed");
        // Simulate an interrupted swap: target missing, .nxdb-prev-<name> present -> restored on startup
        const auto prev = load / "0100F2C0115B6000" / (".nxdb-prev-" + fps->name);
        std::filesystem::rename(folder, prev, ec);
        Check(!std::filesystem::exists(folder) && std::filesystem::exists(prev), "simulated interrupted swap");
        {
            Nxdb::Client recovered(data, load, FileUrl(dist), key);
            Check(std::filesystem::exists(folder / "mod.json") && !std::filesystem::exists(prev), "interrupted update restored on startup");
        }
        // Hardened SafeEntryName checks (Windows reserved names, trailing dot/space, control chars)
        Check(Nxdb::SafeEntryName("exefs/main.nxpatch"), "safe entry name allowed");
        Check(!Nxdb::SafeEntryName("exefs/CON.txt") && !Nxdb::SafeEntryName("exefs/nul"), "windows reserved names refused");
        Check(!Nxdb::SafeEntryName("exefs/bad .txt") || !Nxdb::SafeEntryName("exefs/bad "), "trailing space refused");
        Check(!Nxdb::SafeEntryName("exefs/bad.") && !Nxdb::SafeEntryName("exefs/\x01"), "trailing dot and control char refused");
        Nxdb::Sha256 other = fps->payload;
        other[0] ^= 1;
        Check(client.StateOf(totk, fps->name, other) == Nxdb::InstallState::UpdateAvailable, "state update available for another hash");
        Check(client.InstallMod(totk, *fps, {}, error), "reinstall over an unchanged copy", error);
        std::ofstream(folder / "mod.json", std::ios::app) << "\n";
        Check(!client.InstallMod(totk, *fps, {}, error), "changed copy not replaced", error);
        Check(client.Uninstall(totk, fps->name, error) && !std::filesystem::exists(folder), "uninstall", error);
        std::filesystem::create_directories(load / "0100F2C0115B6000" / "My mod", ec);
        Check(client.StateOf(totk, "My mod", fps->payload) == Nxdb::InstallState::Foreign, "foreign folder");
        Nxdb::Mod same = *fps;
        same.name = "My mod";
        Check(!client.InstallMod(totk, same, {}, error), "foreign folder not replaced", error);
        Nxdb::Mod bad = *fps;
        bad.payload[5] ^= 1;
        Check(!client.InstallMod(totk, bad, {}, error), "wrong hash refused", error);
        Check(!client.Uninstall(totk, "My mod", error), "foreign folder not uninstalled", error);
    }

    if (argc > 5 && std::string(argv[5]) == "network" && ut != nullptr && !ut->external.empty())
    {
        const Nxdb::External & fr = ut->external[0];
        uint64_t last = 0;
        Check(client.InstallExternal(undertale, fr, [&](uint64_t done, uint64_t) { last = done; return true; }, error), "install Undertale FR over HTTPS", error);
        const auto folder = load / "010080B00AD66000" / std::filesystem::path(std::u8string(fr.name.begin(), fr.name.end()));
        Check(std::filesystem::exists(folder / "romfs" / "game.win") && std::filesystem::exists(folder / "romfs" / "mus_ohyes.ogg"), "romfs files extracted");
        Check(!std::filesystem::exists(folder / "romfs_metadata.bin") && !std::filesystem::exists(folder / "ReadMe.txt"), "files outside the mod folders left out");
        Check(std::filesystem::file_size(folder / "romfs" / "game.win", ec) == 76405408, "game.win size");
        Check(client.StateOf(undertale, fr.name, fr.sha256) == Nxdb::InstallState::Installed, "translation installed");
        Check(last == fr.size, "progress reaches the archive size");
        bool cancelled = false;
        Nxdb::External copy = fr;
        copy.name = "Cancelled";
        Check(!client.InstallExternal(undertale, copy, [&](uint64_t done, uint64_t) { cancelled = true; return done < 1000000; }, error) && cancelled &&
                  !std::filesystem::exists(load / "010080B00AD66000" / "Cancelled"),
              "cancel stops the download", error);
    }

    // An external mod of loose files (UltraCam: exefs/main.npdm and exefs/subsdk3 from its author's repository)
    const Nxdb::External * loose = nullptr;
    for (size_t i = 0; game != nullptr && i < game->external.size(); i++)
    {
        loose = !game->external[i].files.empty() && game->external[i].url.empty() ? &game->external[i] : loose;
    }
    if (loose != nullptr)
    {
        Check(Nxdb::Client::ExternalId(*loose) != loose->sha256, "loose files: known by the hash of their hashes");
        Nxdb::External changed = *loose;
        changed.files[0].sha256[0] ^= 1;
        Check(Nxdb::Client::ExternalId(changed) != Nxdb::Client::ExternalId(*loose), "a changed file changes the id");
    }
    if (argc > 5 && std::string(argv[5]) == "network" && loose != nullptr)
    {
        uint64_t last = 0, total = 0, expected = 0;
        for (const Nxdb::ExternalFile & file : loose->files)
        {
            expected += file.size;
        }
        Check(client.InstallExternal(totk, *loose, [&](uint64_t done, uint64_t all) { last = done; total = all; return true; }, error),
              "install loose files over HTTPS", error);
        const auto folder = load / "0100F2C0115B6000" / std::filesystem::path(std::u8string(loose->name.begin(), loose->name.end()));
        for (const Nxdb::ExternalFile & file : loose->files)
        {
            Check(std::filesystem::file_size(folder / std::filesystem::path(std::u8string(file.path.begin(), file.path.end())), ec) == file.size,
                  "loose file in place");
        }
        Check(last == expected && total == expected, "one progress over all the files");
        Check(client.StateOf(totk, loose->name, Nxdb::Client::ExternalId(*loose)) == Nxdb::InstallState::Installed, "loose files installed");
        Check(std::filesystem::is_empty(data / "nxdb" / "downloads", ec), "downloads removed");
        Check(client.Uninstall(totk, loose->name, error), "uninstall loose files", error);
    }

    std::printf("%s (%d failures)\n", g_failures == 0 ? "ALL PASS" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
