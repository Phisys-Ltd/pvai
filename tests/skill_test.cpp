// installSkills(): fresh home, outdated managed copy, user file, symlink.
#include "skill.h"
#include "support.h"

#include <unistd.h>

#include <fstream>
#include <sstream>

using namespace pvai;
using namespace pvai::test;
namespace fs = std::filesystem;

static std::string slurp(const std::string &p)
{
    std::ifstream in(p, std::ios::binary);
    std::stringstream b;
    b << in.rdbuf();
    return b.str();
}

static void put(const std::string &p, const std::string &s)
{
    fs::create_directories(fs::path(p).parent_path());
    std::ofstream(p, std::ios::binary) << s;
}

int main()
{
    TestHome home;
    const std::string content = kSkillContent;
    check(content.find("\nmanaged-by: pvai\n") != std::string::npos, "embedded skill carries the marker");
    const std::string c = home.path + "/.claude/skills/pvai/SKILL.md";
    const std::string a = home.path + "/.agents/skills/pvai/SKILL.md";

    check(std::string(kSkillSummary).rfind("pvai skill: ", 0) == 0 && std::string(kSkillSummary).find("\xF0\x9F\x94\x8A") != std::string::npos,
          "summary constant");
    auto miss = checkSkills(home.path);
    check(miss.size() == 2 && miss[0].status == "missing" && miss[1].status == "missing" && !fs::exists(c), "check on a fresh home: missing, nothing written");
    auto res = installSkills(home.path);
    check(res.size() == 2 && res[0].path == c && res[1].path == a && res[0].status == "written" && res[1].status == "written", "structured: written");
    fs::remove(c);
    fs::remove(a);
    std::vector<std::string> lines;
    auto asLines = [&](const std::vector<SkillResult> &r) {
        std::vector<std::string> l;
        for (const auto &x : r)
            l.push_back(skillLogLine(x));
        return l;
    };
    lines = asLines(installSkills(home.path));
    check(lines.size() == 2 && slurp(c) == content && slurp(a) == content, "fresh home: both written with the embedded content");
    check(lines[0].find("written") != std::string::npos, "log says written");
    check(checkSkills(home.path)[0].status == "installed", "check: installed");
    lines = asLines(installSkills(home.path));
    check(lines[0].find("up to date") != std::string::npos && lines[1].find("up to date") != std::string::npos, "second run: up to date");

    put(c, "---\nname: pvai\nmanaged-by: pvai\n---\nold text\n");
    check(checkSkills(home.path)[0].status == "outdated" && slurp(c).find("old text") != std::string::npos, "check: outdated, not rewritten");
    lines = asLines(installSkills(home.path));
    check(slurp(c) == content && lines[0].find("written") != std::string::npos, "managed copy with old content rewritten");

    const std::string mine = "---\nname: pvai\ndescription: mine\n---\nmy own\n";
    put(a, mine);
    check(checkSkills(home.path)[1].status == "user file", "check: user file");
    lines = asLines(installSkills(home.path));
    check(slurp(a) == mine && lines[1].find("user file") != std::string::npos, "user file without marker untouched");

#ifdef _WIN32
    // Symlinks need developer mode there, and pvai does not look for them.
    std::printf("skip symlink cases (Windows)\n");
#else
    fs::remove(c);
    put(home.path + "/target.md", "x");
    fs::create_symlink(home.path + "/target.md", c);
    check(checkSkills(home.path)[0].status == "symlink", "check: symlink");
    check(installSkills(home.path)[0].status == "symlink", "install: symlink");
    check(fs::is_symlink(c) && slurp(home.path + "/target.md") == "x", "symlink left alone");
#endif

    TestHome ro; // unwritable parent: no throw, one line each
    fs::permissions(ro.path, fs::perms::owner_read | fs::perms::owner_exec);
    res = installSkills(ro.path);
    fs::permissions(ro.path, fs::perms::owner_all);
    check(res.size() == 2 && (res[0].status == "error" || getuid() == 0), "unwritable home: logged, no crash");
    return finish();
}
