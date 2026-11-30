// The ".jsonl listing" pair: two places that list a directory's .jsonl files in sorted order.
#include <algorithm>
#include <filesystem>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

// After retro.cpp:962 (parseClaudeSession's subagent transcripts): the work after the listing is
// counting them.
std::size_t countSubagentFiles(const fs::path& subDir)
{
    std::error_code ec;
    std::vector<fs::path> subFiles;
    for (const auto& entry : fs::directory_iterator(subDir, ec))
        if (entry.is_regular_file() && entry.path().extension() == ".jsonl")
            subFiles.push_back(entry.path());
    std::sort(subFiles.begin(), subFiles.end());
    return subFiles.size();
}

// After retro.cpp:1665 (the sessions of a project directory): the work after the listing is the
// name of the last one.
fs::path lastSessionFile(const fs::path& projDir)
{
    std::error_code ec;
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(projDir, ec))
        if (entry.is_regular_file() && entry.path().extension() == ".jsonl")
            files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    return files.empty() ? fs::path() : files.back();
}
