#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <iomanip>
#include <cstring>
#include <fcntl.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {
constexpr const char* kProgram = "intercept-audio";
constexpr const char* kVersion = "1.1.0";
volatile std::sig_atomic_t g_interrupted = 0;

void handleSigint(int) { g_interrupted = 1; }

std::string trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool executableOnPath(const std::string& command) {
    if (command.empty()) return false;
    if (command.find('/') != std::string::npos) {
        return ::access(command.c_str(), X_OK) == 0;
    }

    const char* pathEnv = std::getenv("PATH");
    if (pathEnv == nullptr) return false;
    std::istringstream paths(pathEnv);
    std::string dir;
    while (std::getline(paths, dir, ':')) {
        if (dir.empty()) dir = ".";
        const fs::path candidate = fs::path(dir) / command;
        if (::access(candidate.c_str(), X_OK) == 0) return true;
    }
    return false;
}

// Runs a command without a shell, captures standard output, and optionally
// discards standard error. This avoids shell interpolation of user paths.
bool captureCommand(const std::vector<std::string>& args,
                    std::string& output,
                    int& exitCode,
                    bool discardStderr = false) {
    if (args.empty()) return false;

    int pipefd[2];
    if (::pipe(pipefd) != 0) {
        std::cerr << "ERROR: Could not create a pipe: " << std::strerror(errno) << '\n';
        return false;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int savedErrno = errno;
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        std::cerr << "ERROR: Could not start " << args.front() << ": "
                  << std::strerror(savedErrno) << '\n';
        return false;
    }

    if (pid == 0) {
        ::close(pipefd[0]);
        if (::dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(126);
        ::close(pipefd[1]);
        if (discardStderr) {
            const int nullfd = ::open("/dev/null", O_WRONLY);
            if (nullfd >= 0) {
                (void)::dup2(nullfd, STDERR_FILENO);
                ::close(nullfd);
            }
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        _exit(errno == ENOENT ? 127 : 126);
    }

    ::close(pipefd[1]);
    char buffer[4096];
    for (;;) {
        const ssize_t count = ::read(pipefd[0], buffer, sizeof(buffer));
        if (count > 0) {
            output.append(buffer, static_cast<std::size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            std::cerr << "ERROR: Failed while reading output from " << args.front()
                      << ": " << std::strerror(errno) << '\n';
            ::close(pipefd[0]);
            int ignoredStatus = 0;
            while (::waitpid(pid, &ignoredStatus, 0) < 0 && errno == EINTR) {}
            return false;
        }
        break;
    }
    ::close(pipefd[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        std::cerr << "ERROR: Could not collect exit status from " << args.front()
                  << ": " << std::strerror(errno) << '\n';
        return false;
    }
    if (WIFEXITED(status)) {
        exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        exitCode = 128 + WTERMSIG(status);
    } else {
        exitCode = 1;
    }
    return true;
}

std::string formatDuration(std::uint64_t microseconds) {
    const std::uint64_t totalSeconds = microseconds / 1000000ULL;
    const std::uint64_t hours = totalSeconds / 3600ULL;
    const std::uint64_t minutes = (totalSeconds / 60ULL) % 60ULL;
    const std::uint64_t seconds = totalSeconds % 60ULL;

    std::ostringstream result;
    result << std::setfill('0') << std::setw(2) << hours << ':'
           << std::setw(2) << minutes << ':' << std::setw(2) << seconds;
    return result.str();
}

bool parseProgressValue(const std::string& line,
                        const std::string& key,
                        std::uint64_t& value) {
    const std::string prefix = key + '=';
    if (line.compare(0, prefix.size(), prefix) != 0) return false;

    const std::string number = line.substr(prefix.size());
    if (number.empty() || number == "N/A") return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long long parsed = std::strtoull(number.c_str(), &end, 10);
    if (errno != 0 || end == number.c_str() || *end != '\0') return false;
    value = static_cast<std::uint64_t>(parsed);
    return true;
}

// Animated terminal status renderer matching LamePaste's Braille spinner,
// cyan color, bar glyphs, spacing, refresh interval, and stderr-only behavior.
// A live recording has no known completion size, so the bar uses a moving
// indeterminate segment instead of inventing a percentage-complete value.
class RecordingProgress final {
public:
    RecordingProgress() = default;
    ~RecordingProgress() { stop(); }

    RecordingProgress(const RecordingProgress&) = delete;
    RecordingProgress& operator=(const RecordingProgress&) = delete;

    void start() noexcept {
        if (!::isatty(STDERR_FILENO))
            return;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            elapsedUs_ = 0;
            outputBytes_ = 0;
            stopping_ = false;
            active_ = true;
            color_ = std::getenv("NO_COLOR") == nullptr;
            const char* term = std::getenv("TERM");
            if (term != nullptr && std::strcmp(term, "dumb") == 0)
                color_ = false;
        }

        try {
            worker_ = std::thread(&RecordingProgress::run, this);
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            active_ = false;
            stopping_ = true;
        }
    }

    void update(std::uint64_t elapsedUs, std::uint64_t outputBytes) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_)
            return;
        elapsedUs_ = elapsedUs;
        outputBytes_ = outputBytes;
        condition_.notify_all();
    }

    void stop() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!active_)
                return;
            stopping_ = true;
            condition_.notify_all();
        }

        if (worker_.joinable())
            worker_.join();

        (void)std::fwrite("\r\033[2K", 1, 5, stderr);
        (void)std::fflush(stderr);

        std::lock_guard<std::mutex> lock(mutex_);
        active_ = false;
    }

private:
    void run() noexcept {
        constexpr std::array<const char*, 10> frames = {
            "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"
        };
        constexpr std::size_t barWidth = 18;
        constexpr std::size_t pulseWidth = 4;
        constexpr std::size_t travel = barWidth - pulseWidth;
        std::size_t frame = 0;
        std::size_t barFrame = 0;

        for (;;) {
            std::uint64_t elapsedCopy = 0;
            std::uint64_t bytesCopy = 0;
            bool colorCopy = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                condition_.wait_for(lock, std::chrono::milliseconds(120),
                                    [this] { return stopping_; });
                if (stopping_)
                    break;
                elapsedCopy = elapsedUs_;
                bytesCopy = outputBytes_;
                colorCopy = color_;
            }

            const char* colorOn = colorCopy ? "\033[36m" : "";
            const char* colorOff = colorCopy ? "\033[0m" : "";
            const std::size_t phase = barFrame % (2U * travel);
            const std::size_t position = phase <= travel
                ? phase : (2U * travel) - phase;
            const std::string label = "Recording " + formatDuration(elapsedCopy);
            std::fprintf(stderr, "\r\033[2K%s%s%s  %-22s  ",
                         colorOn, frames[frame], colorOff, label.c_str());
            for (std::size_t index = 0; index < barWidth; ++index) {
                const bool filled = index >= position && index < position + pulseWidth;
                std::fputs(filled ? "━" : "─", stderr);
            }
            std::fprintf(stderr, "  %llu bytes",
                         static_cast<unsigned long long>(bytesCopy));
            (void)std::fflush(stderr);
            frame = (frame + 1U) % frames.size();
            ++barFrame;
        }
    }

    std::mutex mutex_;
    std::condition_variable condition_;
    std::thread worker_;
    bool active_ = false;
    bool stopping_ = true;
    bool color_ = false;
    std::uint64_t elapsedUs_ = 0;
    std::uint64_t outputBytes_ = 0;
};

// FFmpeg's machine-readable progress stream is captured from stdout. Its
// normal status display is disabled, while actual errors remain visible on
// stderr. The animated meter is shown only on an interactive terminal.
bool runFfmpegWithProgress(const std::vector<std::string>& args, int& exitCode) {
    if (args.empty()) return false;

    int pipefd[2];
    if (::pipe(pipefd) != 0) {
        std::cerr << "ERROR: Could not create the FFmpeg progress pipe: "
                  << std::strerror(errno) << '\n';
        return false;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int savedErrno = errno;
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        std::cerr << "ERROR: Could not start FFmpeg: " << std::strerror(savedErrno) << '\n';
        return false;
    }

    if (pid == 0) {
        ::close(pipefd[0]);
        if (::dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(126);
        ::close(pipefd[1]);
        (void)::signal(SIGINT, SIG_DFL);

        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        std::cerr << "ERROR: Could not execute FFmpeg: " << std::strerror(errno) << '\n';
        _exit(errno == ENOENT ? 127 : 126);
    }

    ::close(pipefd[1]);
    std::string pending;
    std::uint64_t elapsedUs = 0;
    std::uint64_t outputBytes = 0;
    RecordingProgress progress;
    progress.start();
    char buffer[2048];

    for (;;) {
        const ssize_t count = ::read(pipefd[0], buffer, sizeof(buffer));
        if (count > 0) {
            pending.append(buffer, static_cast<std::size_t>(count));
            std::size_t newline = std::string::npos;
            while ((newline = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, newline);
                pending.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();

                (void)parseProgressValue(line, "out_time_us", elapsedUs);
                // Some FFmpeg builds expose out_time_ms instead of
                // out_time_us. Both fields contain microseconds.
                if (line.rfind("out_time_us=", 0) != 0) {
                    (void)parseProgressValue(line, "out_time_ms", elapsedUs);
                }
                (void)parseProgressValue(line, "total_size", outputBytes);

                if (line == "progress=continue" || line == "progress=end") {
                    progress.update(elapsedUs, outputBytes);
                }
            }
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            std::cerr << "ERROR: Failed while reading FFmpeg progress: "
                      << std::strerror(errno) << '\n';
            ::close(pipefd[0]);
            progress.stop();
            int ignoredStatus = 0;
            while (::waitpid(pid, &ignoredStatus, 0) < 0 && errno == EINTR) {}
            return false;
        }
        break;
    }
    ::close(pipefd[0]);
    progress.stop();

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        std::cerr << "ERROR: Could not collect FFmpeg's exit status: "
                  << std::strerror(errno) << '\n';
        return false;
    }
    if (WIFEXITED(status)) {
        exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        exitCode = 128 + WTERMSIG(status);
    } else {
        exitCode = 1;
    }
    return true;
}

bool confirmOverwrite(const fs::path& outputPath) {
    for (;;) {
        std::cout << "File exists overwrite? (Y/n): " << std::flush;
        std::string answer;
        if (!std::getline(std::cin, answer)) {
            std::cerr << "\nERROR: Could not read overwrite confirmation. Existing file was left unchanged.\n";
            return false;
        }
        answer = trim(answer);
        if (answer.empty() || answer == "y" || answer == "Y" ||
            answer == "yes" || answer == "YES" || answer == "Yes") {
            return true;
        }
        if (answer == "n" || answer == "N" || answer == "no" ||
            answer == "NO" || answer == "No") {
            std::cout << "Cancelled. Existing file was left unchanged:\n  "
                      << outputPath.string() << '\n';
            return false;
        }
        std::cout << "Please answer Y or n.\n";
    }
}

std::vector<std::string> sourceNames(const std::string& sourceListing) {
    std::vector<std::string> names;
    std::istringstream lines(sourceListing);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string id;
        std::string name;
        if (fields >> id >> name) names.push_back(name);
    }
    return names;
}

void printUsage(std::ostream& out) {
    out << "Usage: " << kProgram << " [--overwrite] <output-file>\n"
        << "       " << kProgram << " --list-sources\n"
        << "       " << kProgram << " --help\n"
        << "       " << kProgram << " --version\n\n"
        << "Records the default playback sink's monitor source to an MP3 file.\n"
        << "The .mp3 extension is appended when it is not present.\n\n"
        << "Options:\n"
        << "  -y, --overwrite   Replace an existing output file without prompting\n"
        << "      --list-sources Show PulseAudio/PipeWire sources and exit\n"
        << "  -h, --help        Show this help\n"
        << "  -V, --version     Show version information\n\n"
        << "Recording settings: MP3 (libmp3lame), 320 kb/s, 48 kHz, stereo.\n"
        << "Press Ctrl+C to stop recording.\n";
}

int listSources() {
    if (!executableOnPath("pactl")) {
        std::cerr << "ERROR: Required command 'pactl' was not found.\n";
        return 1;
    }
    std::string defaultSink;
    int code = 0;
    if (!captureCommand({"pactl", "get-default-sink"}, defaultSink, code, true) ||
        code != 0 || trim(defaultSink).empty()) {
        std::cerr << "ERROR: Could not determine the default audio sink.\n";
        return 1;
    }
    std::string listing;
    if (!captureCommand({"pactl", "list", "short", "sources"}, listing, code) || code != 0) {
        std::cerr << "ERROR: Could not list audio sources with pactl.\n";
        return 1;
    }
    std::cout << "Default playback sink: " << trim(defaultSink) << "\n\n"
              << "Available sources:\n" << listing;
    return 0;
}

bool fileHasData(const fs::path& file) {
    std::error_code ec;
    return fs::is_regular_file(file, ec) && !ec && fs::file_size(file, ec) > 0 && !ec;
}
} // namespace

int main(int argc, char** argv) {
    bool overwrite = false;
    bool endOptions = false;
    bool listSourcesOnly = false;
    std::string outputArg;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (!endOptions && (arg == "--help" || arg == "-h")) {
            printUsage(std::cout);
            return 0;
        }
        if (!endOptions && (arg == "--version" || arg == "-V")) {
            std::cout << kProgram << ' ' << kVersion
                      << " ---- Lamer 01101100 01100001 01101101 01100101 01110010\n";
            return 0;
        }
        if (!endOptions && (arg == "--overwrite" || arg == "-y")) {
            overwrite = true;
            continue;
        }
        if (!endOptions && arg == "--list-sources") {
            listSourcesOnly = true;
            continue;
        }
        if (!endOptions && arg == "--") {
            endOptions = true;
            continue;
        }
        if (!endOptions && !arg.empty() && arg[0] == '-') {
            std::cerr << "ERROR: Unknown option: " << arg << "\n\n";
            printUsage(std::cerr);
            return 2;
        }
        if (!outputArg.empty()) {
            std::cerr << "ERROR: Specify exactly one output filename.\n\n";
            printUsage(std::cerr);
            return 2;
        }
        outputArg = arg;
    }

    if (listSourcesOnly) {
        if (!outputArg.empty() || overwrite) {
            std::cerr << "ERROR: --list-sources cannot be combined with an output filename or --overwrite.\n";
            return 2;
        }
        return listSources();
    }

    if (outputArg.empty()) {
        std::cerr << "ERROR: An output filename is required.\n\n";
        printUsage(std::cerr);
        return 2;
    }
    if (outputArg == "-") {
        std::cerr << "ERROR: Use a filename; writing an MP3 stream to standard output is not supported.\n";
        return 2;
    }

    if (outputArg.size() < 4 || outputArg.substr(outputArg.size() - 4) != ".mp3") {
        outputArg += ".mp3";
    }

    if (!executableOnPath("pactl")) {
        std::cerr << "ERROR: Required command 'pactl' was not found. Install the PulseAudio/PipeWire utilities.\n";
        return 1;
    }
    if (!executableOnPath("ffmpeg")) {
        std::cerr << "ERROR: Required command 'ffmpeg' was not found. Install FFmpeg with MP3 encoding support.\n";
        return 1;
    }

    std::string sinkOutput;
    int commandCode = 0;
    if (!captureCommand({"pactl", "get-default-sink"}, sinkOutput, commandCode, true) ||
        commandCode != 0 || trim(sinkOutput).empty()) {
        std::cerr << "ERROR: Could not determine the default audio sink.\n"
                  << "Check that your PulseAudio/PipeWire audio session is running.\n";
        return 1;
    }
    const std::string defaultSink = trim(sinkOutput);
    const std::string monitor = defaultSink + ".monitor";

    std::string sourceListing;
    if (!captureCommand({"pactl", "list", "short", "sources"}, sourceListing, commandCode) ||
        commandCode != 0) {
        std::cerr << "ERROR: Could not list audio sources with pactl.\n";
        return 1;
    }
    const auto names = sourceNames(sourceListing);
    bool monitorFound = false;
    for (const auto& name : names) {
        if (name == monitor) {
            monitorFound = true;
            break;
        }
    }
    if (!monitorFound) {
        std::cerr << "ERROR: Could not find the monitor source:\n  " << monitor
                  << "\n\nAvailable monitor sources:\n";
        std::istringstream lines(sourceListing);
        std::string line;
        bool any = false;
        while (std::getline(lines, line)) {
            if (line.find("monitor") != std::string::npos) {
                std::cerr << "  " << line << '\n';
                any = true;
            }
        }
        if (!any) std::cerr << "  (none reported)\n";
        std::cerr << "\nUse '" << kProgram << " --list-sources' to inspect all sources.\n";
        return 1;
    }

    std::error_code fsError;
    fs::path outputPath = fs::absolute(fs::path(outputArg), fsError).lexically_normal();
    if (fsError) {
        std::cerr << "ERROR: Could not resolve the output path: " << fsError.message() << '\n';
        return 1;
    }
    const bool outputExists = fs::exists(outputPath, fsError);
    if (fsError) {
        std::cerr << "ERROR: Could not check the output path: " << fsError.message() << '\n';
        return 1;
    }
    if (outputExists && fs::is_directory(outputPath, fsError)) {
        std::cerr << "ERROR: The output path is a directory: " << outputPath.string() << '\n';
        return 1;
    }
    if (fsError) {
        std::cerr << "ERROR: Could not inspect the output path: " << fsError.message() << '\n';
        return 1;
    }
    if (outputExists && !overwrite) {
        if (!confirmOverwrite(outputPath)) return 0;
        overwrite = true;
    }

    struct sigaction action{};
    action.sa_handler = handleSigint;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (::sigaction(SIGINT, &action, nullptr) != 0) {
        std::cerr << "WARNING: Could not install Ctrl+C handler; FFmpeg will still run.\n";
    }

    std::cout << "\n============================================================\n"
              << " INTERCEPT-AUDIO " << kVersion << "\n"
              << "============================================================\n\n"
              << "Default playback sink:\n  " << defaultSink << "\n\n"
              << "Capture source:\n  " << monitor << "\n\n"
              << "Output:\n  " << outputPath.string() << "\n\n"
              << "Everything played through the current default playback output will be recorded.\n"
              << "Play audio in Firefox or another application.\n"
              << "Press Ctrl+C when finished.\n\n"
              << "============================================================\n\n"
              << std::flush;

    std::vector<std::string> ffmpegArgs = {
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-nostats",
        "-stats_period", "0.5", "-progress", "pipe:1", "-f", "pulse",
        "-i", monitor, "-vn", "-c:a", "libmp3lame", "-b:a", "320k",
        "-ar", "48000", "-ac", "2", outputPath.string()
    };
    if (overwrite) ffmpegArgs.insert(ffmpegArgs.begin() + 1, "-y");

    int ffmpegCode = 0;
    if (!runFfmpegWithProgress(ffmpegArgs, ffmpegCode)) return 1;

    if (g_interrupted != 0) {
        std::cout << "\nRecording stopped by Ctrl+C.\n";
        if (fileHasData(outputPath)) {
            std::cout << "Captured output (check it before use):\n  " << outputPath.string() << '\n';
            return 0;
        }
        std::cerr << "WARNING: No non-empty output file was found.\n";
        return 1;
    }

    if (ffmpegCode != 0) {
        std::cerr << "\nERROR: FFmpeg failed with exit status " << ffmpegCode << ".\n";
        if (fileHasData(outputPath)) {
            std::cerr << "A partial recording may exist; inspect it before use:\n  "
                      << outputPath.string() << '\n';
        }
        return ffmpegCode > 0 && ffmpegCode < 126 ? ffmpegCode : 1;
    }

    if (!fileHasData(outputPath)) {
        std::cerr << "ERROR: FFmpeg reported success, but the output file is missing or empty:\n  "
                  << outputPath.string() << '\n';
        return 1;
    }
    std::cout << "\n============================================================\n"
              << " Recording complete.\n"
              << " Saved to:\n   " << outputPath.string() << "\n"
              << "============================================================\n";
    return 0;
}
