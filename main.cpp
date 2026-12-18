#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <clocale>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utmpx.h>

namespace fs = std::filesystem;

[[noreturn]] void fail(const std::string& action)
{
    throw std::system_error(errno, std::generic_category(), action);
}

class File {
public:
    explicit File(int fd = -1) : fd_(fd) {}
    ~File() { close(); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    int get() const { return fd_; }
    void close()
    {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
    }

private:
    int fd_;
};

int open_file(const fs::path& path, int flags, mode_t mode = 0600)
{
    int fd = open(path.c_str(), flags | O_CLOEXEC, mode);
    if (fd < 0) fail(path.string());
    return fd;
}

ssize_t read_bytes(int fd, char* data, std::size_t size)
{
    ssize_t result;
    do {
        result = read(fd, data, size);
    } while (result < 0 && errno == EINTR);
    if (result < 0) fail("Чтение");
    return result;
}

void write_bytes(int fd, const char* data, std::size_t size)
{
    while (size > 0) {
        const ssize_t written = write(fd, data, size);
        if (written < 0 && errno == EINTR) continue;
        if (written < 0) fail("Запись");
        data += written;
        size -= static_cast<std::size_t>(written);
    }
}

std::ifstream input(const fs::path& path)
{
    std::ifstream stream(path);
    if (!stream) throw std::runtime_error("Не удалось открыть " + path.string());
    return stream;
}

std::string timestamp(time_t seconds = time(nullptr))
{
    std::tm local{};
    if (!localtime_r(&seconds, &local)) return std::to_string(seconds);
    std::ostringstream result;
    result << std::put_time(&local, "%Y-%m-%d %H:%M:%S %z");
    return result.str();
}

int number(const std::string& text, int minimum)
{
    int value = 0;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end || value < minimum) {
        throw std::runtime_error("Недопустимое число: " + text);
    }
    return value;
}

struct CpuProcess {
    unsigned long long ticks;
    std::string name;
};

struct CpuSample {
    unsigned long long ticks = 0;
    int cores = 0;
    std::map<std::pair<int, std::string>, CpuProcess> processes;
};

CpuSample cpu_sample()
{
    CpuSample sample;
    auto totals = input("/proc/stat");
    std::string line;
    std::getline(totals, line);
    std::istringstream cpu(line);
    std::string label;
    cpu >> label;
    unsigned long long field;
    for (int i = 0; i < 8 && cpu >> field; ++i) sample.ticks += field;
    while (std::getline(totals, line) && line.compare(0, 3, "cpu") == 0) ++sample.cores;

    for (const auto& entry : fs::directory_iterator("/proc")) {
        const auto name = entry.path().filename().string();
        int pid = 0;
        const auto end = name.data() + name.size();
        const auto parsed = std::from_chars(name.data(), end, pid);
        if (parsed.ec != std::errc{} || parsed.ptr != end || pid <= 0) continue;

        std::ifstream stat(entry.path() / "stat");
        if (!std::getline(stat, line, '\0')) continue;
        const auto first = line.find('(');
        const auto last = line.rfind(')');
        if (first == std::string::npos || last == std::string::npos || last + 2 >= line.size()) continue;

        std::istringstream fields(line.substr(last + 2));
        std::array<std::string, 20> values;
        for (auto& value : values) fields >> value;
        if (!fields) continue;
        sample.processes[{pid, values[19]}] = {
            std::stoull(values[11]) + std::stoull(values[12]),
            line.substr(first + 1, last - first - 1)
        };
    }
    return sample;
}

int cpu_top(int seconds, bool repeat)
{
    auto before = cpu_sample();
    do {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        auto after = cpu_sample();
        std::vector<std::tuple<double, int, std::string>> ranking;
        if (after.ticks > before.ticks) {
            for (const auto& [key, process] : after.processes) {
                const auto previous = before.processes.find(key);
                if (previous == before.processes.end() || process.ticks < previous->second.ticks) continue;
                const double load = 100.0 * after.cores * (process.ticks - previous->second.ticks) /
                                    (after.ticks - before.ticks);
                ranking.emplace_back(-load, key.first, process.name);
            }
        }
        std::sort(ranking.begin(), ranking.end());
        std::cout << '[' << timestamp() << "] PID\tCPU %\tИмя\n" << std::fixed << std::setprecision(2);
        for (std::size_t i = 0; i < std::min<std::size_t>(3, ranking.size()); ++i) {
            const auto& [load, pid, name] = ranking[i];
            std::cout << pid << '\t' << -load << '\t' << std::quoted(name) << '\n';
        }
        std::cout << std::flush;
        before = std::move(after);
    } while (repeat);
    return 0;
}

std::string memory_size(long long kib)
{
    constexpr double gib_in_kib = 1024.0 * 1024.0;
    std::ostringstream result;
    result << std::fixed << std::setprecision(2);
    if (kib >= gib_in_kib) result << kib / gib_in_kib << " ГиБ";
    else result << kib / 1024.0 << " МиБ";
    return result.str();
}

int memory()
{
    std::map<std::string, long long> values;
    auto stream = input("/proc/meminfo");
    std::string line;
    while (std::getline(stream, line)) {
        std::istringstream row(line);
        std::string key;
        long long value;
        if (row >> key >> value) values[key] = value;
    }
    const auto total = values.at("MemTotal:");
    const auto free = values.at("MemFree:");
    const auto available = values.count("MemAvailable:") ? values.at("MemAvailable:") : free;
    std::cout << "Всего: " << memory_size(total) << '\n'
              << "Занято: " << memory_size(total - available) << '\n'
              << "Доступно: " << memory_size(available) << '\n'
              << "Свободно физически: " << memory_size(free) << '\n';
    return 0;
}

int largest(const fs::path& root, std::size_t count)
{
    using SizedFile = std::pair<std::uintmax_t, fs::path>;
    std::vector<SizedFile> smallest_first;
    const auto better = [](const SizedFile& left, const SizedFile& right) {
        if (left.first != right.first) return left.first > right.first;
        return left.second < right.second;
    };
    bool incomplete = false;
    const auto visit = [&](const auto& self, const fs::path& dir) -> void {
        std::error_code error;
        fs::directory_iterator it(dir, error);
        while (!error && it != fs::directory_iterator{}) {
            const auto path = it->path();
            const auto status = it->symlink_status(error);
            if (!error && fs::is_directory(status)) self(self, path);
            if (!error && fs::is_regular_file(status)) {
                const auto size = it->file_size(error);
                if (!error) {
                    smallest_first.emplace_back(size, path);
                    std::push_heap(smallest_first.begin(), smallest_first.end(), better);
                    if (smallest_first.size() > count) {
                        std::pop_heap(smallest_first.begin(), smallest_first.end(), better);
                        smallest_first.pop_back();
                    }
                }
            }
            if (error) {
                std::cerr << "Пропущено: " << path.string() << ": " << error.message() << '\n';
                incomplete = true;
            }
            it.increment(error);
        }
        if (error) {
            std::cerr << "Пропущено: " << dir.string() << ": " << error.message() << '\n';
            incomplete = true;
        }
    };
    visit(visit, root);
    std::sort(smallest_first.begin(), smallest_first.end(), better);
    for (const auto& [size, path] : smallest_first) {
        std::cout << std::fixed << std::setprecision(6) << size / 1048576.0
                  << " МиБ\t" << path.string() << '\n';
    }
    return incomplete;
}

class DemoDirectory {
public:
    explicit DemoDirectory(const fs::path& parent)
    {
        std::string pattern = (parent / "demo-XXXXXX").string();
        if (!mkdtemp(pattern.data())) fail("Временный каталог");
        path = pattern;
    }
    ~DemoDirectory()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    fs::path path;
};

int watch(const fs::path& path, bool demo)
{
    File notifier(inotify_init1(IN_CLOEXEC));
    if (notifier.get() < 0) fail("inotify_init1");
    const std::map<uint32_t, const char*> labels = {
        {IN_CREATE, "СОЗДАН"}, {IN_MODIFY, "ИЗМЕНЁН"}, {IN_DELETE, "УДАЛЁН"},
        {IN_MOVED_FROM, "ПЕРЕМЕЩЁН ИЗ"}, {IN_MOVED_TO, "ПЕРЕМЕЩЁН В"}
    };
    uint32_t mask = IN_ONLYDIR;
    for (const auto& [flag, label] : labels) mask |= flag;
    if (inotify_add_watch(notifier.get(), path.c_str(), mask) < 0) fail(path.string());
    std::cout << "Наблюдение: " << path.string() << std::endl;
    if (demo) {
        const auto file = path / "example.txt";
        {
            File output(open_file(file, O_CREAT | O_EXCL | O_WRONLY));
            write_bytes(output.get(), "demo\n", 5);
        }
        fs::remove(file);
    }

    alignas(inotify_event) std::array<char, 16384> buffer;
    bool deleted = false;
    do {
        const auto size = read_bytes(notifier.get(), buffer.data(), buffer.size());
        for (ssize_t offset = 0; offset < size;) {
            inotify_event event;
            std::memcpy(&event, buffer.data() + offset, sizeof event);
            const auto name = buffer.data() + offset + sizeof event;
            if (event.mask & IN_Q_OVERFLOW) std::cerr << "Очередь inotify переполнена\n";
            if (event.mask & IN_IGNORED) throw std::runtime_error("Каталог больше недоступен");
            for (const auto& [flag, label] : labels) {
                if (event.mask & flag) {
                    std::cout << timestamp() << ' ' << label << ' '
                              << std::quoted(event.len ? name : "") << std::endl;
                }
            }
            if ((event.mask & IN_DELETE) && event.len && std::strcmp(name, "example.txt") == 0) deleted = true;
            offset += sizeof event + event.len;
        }
    } while (!demo || !deleted);
    return 0;
}

struct stat file_stat(int fd)
{
    struct stat status{};
    if (fstat(fd, &status) < 0) fail("fstat");
    return status;
}

bool same_version(const struct stat& a, const struct stat& b)
{
    return a.st_size == b.st_size && a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
           a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
}

int backup(const fs::path& source, const fs::path& directory)
{
    File original(open_file(source, O_RDONLY | O_NONBLOCK));
    if (!S_ISREG(file_stat(original.get()).st_mode)) {
        throw std::runtime_error("Источник должен быть обычным файлом");
    }
    fs::create_directories(directory);
    const auto destination = directory / "copy";
    const auto journal = directory / "backup.log";
    const auto lock_path = directory / ".lock";

    for (const auto& path : {destination, journal, lock_path}) {
        if (fs::exists(path) && fs::equivalent(source, path)) {
            throw std::runtime_error("Источник совпадает со служебным файлом: " + path.string());
        }
    }
    File lock(open_file(lock_path, O_CREAT | O_WRONLY));
    if (flock(lock.get(), LOCK_EX) < 0) fail("flock");
    const auto initial = file_stat(original.get());

    const auto record = [&](const char* operation, const std::string& message = {}) {
        File log(open_file(journal, O_CREAT | O_WRONLY | O_APPEND));
        std::ostringstream line;
        line << timestamp() << ' ' << operation << ' ' << std::quoted(source.string());
        if (!message.empty()) line << ' ' << std::quoted(message);
        line << '\n';
        const auto text = line.str();
        write_bytes(log.get(), text.data(), text.size());
    };

    const char* operation = "COPY";
    try {
        struct stat previous{};
        if (stat(destination.c_str(), &previous) == 0 && S_ISREG(previous.st_mode) &&
            same_version(initial, previous)) {
            operation = "SKIP";
        } else {
            DemoDirectory temp(directory);
            const auto copy = temp.path / "copy";
            File output(open_file(copy, O_CREAT | O_EXCL | O_WRONLY));
            std::array<char, 65536> buffer;
            while (const auto size = read_bytes(original.get(), buffer.data(), buffer.size())) {
                write_bytes(output.get(), buffer.data(), size);
            }
            if (!same_version(initial, file_stat(original.get()))) {
                throw std::runtime_error("Источник изменился во время копирования. Повтори запуск.");
            }
            const timespec times[] = {initial.st_atim, initial.st_mtim};
            if (futimens(output.get(), times) < 0 || fsync(output.get()) < 0) fail(copy.string());
            fs::rename(copy, destination);
        }
    } catch (const std::exception& error) {
        record("ERROR", error.what());
        throw;
    }
    record(operation);
    std::cout << operation << '\t' << destination.string() << '\n';
    return 0;
}

int system_report()
{
    utsname host{};
    if (uname(&host) < 0) fail("uname");
    auto uptime = input("/proc/uptime");
    auto load = input("/proc/loadavg");
    auto stat = input("/proc/stat");
    double seconds;
    std::array<std::string, 3> averages;
    if (!(uptime >> seconds) || !(load >> averages[0] >> averages[1] >> averages[2])) {
        throw std::runtime_error("Не удалось прочитать время работы или среднюю нагрузку");
    }
    std::string line;
    std::getline(stat, line);
    unsigned cores = 0;
    while (std::getline(stat, line) && line.compare(0, 3, "cpu") == 0) ++cores;
    const auto duration = static_cast<long long>(seconds);
    std::cout << "Ядро: " << host.sysname << ' ' << host.release << '\n'
              << "Хост: " << host.nodename << '\n'
              << "Время работы: " << duration / 86400 << " д. "
              << duration / 3600 % 24 << " ч. " << duration / 60 % 60 << " мин. "
              << duration % 60 << " с.\n"
              << "Логические ядра: " << cores << '\n'
              << "Средняя нагрузка (1, 5, 15 мин): " << averages[0] << " / "
              << averages[1] << " / " << averages[2] << '\n';
    return 0;
}

int sessions(const fs::path& path)
{
    File check(open_file(path, O_RDONLY));
    if (utmpxname(path.c_str()) != 0) fail(path.string());
    std::cout << "Пользователь\tТерминал\tВремя входа\n";
    setutxent();
    for (;;) {
        errno = 0;
        const auto* entry = getutxent();
        if (!entry) {
            const int error = errno;
            endutxent();
            if (error != 0 && error != ESRCH) {
                errno = error;
                fail(path.string());
            }
            return 0;
        }
        if (entry->ut_type == USER_PROCESS && entry->ut_user[0]) {
            std::cout << std::string(entry->ut_user, strnlen(entry->ut_user, sizeof entry->ut_user))
                      << '\t' << std::string(entry->ut_line, strnlen(entry->ut_line, sizeof entry->ut_line))
                      << '\t' << timestamp(entry->ut_tv.tv_sec) << '\n';
        }
    }
}

int demo_sessions(const fs::path& build_dir)
{
    DemoDirectory temp(build_dir);
    const auto path = temp.path / "utmp";
    {
        File output(open_file(path, O_CREAT | O_EXCL | O_WRONLY));
        utmpx entry{};
        entry.ut_type = USER_PROCESS;
        std::strcpy(entry.ut_user, "student");
        std::strcpy(entry.ut_line, "pts/0");
        entry.ut_tv.tv_sec = 1797508800;
        write_bytes(output.get(), reinterpret_cast<const char*>(&entry), sizeof entry);
        std::strcpy(entry.ut_user, "demo");
        std::strcpy(entry.ut_line, "pts/1");
        write_bytes(output.get(), reinterpret_cast<const char*>(&entry), sizeof entry);
    }
    std::cout << "Учебный файл utmp\n";
    return sessions(path);
}

int fd_limit(bool full, int requested)
{
    rlimit original{};
    if (getrlimit(RLIMIT_NOFILE, &original) < 0) fail("getrlimit");
    auto limit = original;
    if (!full) {
        limit.rlim_cur = std::min(limit.rlim_cur, static_cast<rlim_t>(requested));
        if (setrlimit(RLIMIT_NOFILE, &limit) < 0) fail("setrlimit");
    }
    std::vector<int> descriptors;
    int failure;
    for (;;) {
        const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            failure = errno;
            break;
        }
        descriptors.push_back(fd);
    }
    for (const auto fd : descriptors) close(fd);
    if (!full && setrlimit(RLIMIT_NOFILE, &original) < 0) fail("setrlimit");
    const auto label = [](rlim_t value) {
        return value == RLIM_INFINITY ? std::string("без ограничений") : std::to_string(value);
    };
    std::cout << "Мягкий лимит: " << label(original.rlim_cur) << '\n'
              << "Жёсткий лимит: " << label(original.rlim_max) << '\n'
              << "Лимит опыта: " << label(limit.rlim_cur) << '\n'
              << "Открыто: " << descriptors.size() << '\n'
              << "Последний дескриптор: "
              << (descriptors.empty() ? "нет" : std::to_string(descriptors.back())) << '\n'
              << "Ошибка: " << (failure == EMFILE ? "EMFILE " : "") << std::strerror(failure) << '\n'
              << "Закрыто: " << descriptors.size() << '\n';
    return failure == EMFILE ? 0 : 1;
}

int tee(int source, const fs::path& output, bool append)
{
    std::signal(SIGPIPE, SIG_IGN);
    const int fd = open(output.c_str(), O_CLOEXEC | O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0666);
    File writer(fd);
    bool failed = fd < 0;
    bool stdout_ok = true;
    bool file_ok = fd >= 0;
    if (failed) std::cerr << "Ошибка записи (" << output.string() << "): " << std::strerror(errno) << '\n';
    std::array<char, 65536> buffer;
    while (stdout_ok || file_ok) {
        const auto size = read_bytes(source, buffer.data(), buffer.size());
        if (!size) break;
        const auto emit = [&](int target, const std::string& label, bool& available) {
            if (!available) return;
            try {
                write_bytes(target, buffer.data(), size);
            } catch (const std::system_error& error) {
                std::cerr << "Ошибка записи (" << label << "): " << error.what() << '\n';
                failed = true;
                available = false;
            }
        };
        emit(STDOUT_FILENO, "stdout", stdout_ok);
        emit(writer.get(), output.string(), file_ok);
    }
    return failed;
}

int count_output(std::vector<std::string> args)
{
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) fail("pipe2");
    File reader(fds[0]);
    File writer(fds[1]);
    const pid_t child = fork();
    if (child < 0) fail("fork");
    if (child == 0) {
        if (dup2(writer.get(), STDOUT_FILENO) < 0) _exit(126);
        reader.close();
        writer.close();
        execvp(argv[0], argv.data());
        const int error = errno;
        perror(argv[0]);
        _exit(error == ENOENT ? 127 : 126);
    }
    writer.close();

    std::uintmax_t lines = 0, words = 0;
    bool in_word = false;
    std::mbstate_t state{};
    std::array<char, 65536> buffer;
    while (const auto size = read_bytes(reader.get(), buffer.data(), buffer.size())) {
        for (ssize_t i = 0; i < size; ++i) {
            if (buffer[i] == '\n') ++lines;
            wchar_t character;
            const bool had_partial = !mbsinit(&state);
            auto decoded = mbrtowc(&character, &buffer[i], 1, &state);
            if (decoded == static_cast<std::size_t>(-1) && had_partial) {
                if (!in_word) ++words;
                in_word = true;
                state = {};
                decoded = mbrtowc(&character, &buffer[i], 1, &state);
            }
            if (decoded == static_cast<std::size_t>(-2)) continue;
            if (decoded == static_cast<std::size_t>(-1)) {
                state = {};
                character = L'\ufffd';
            }
            const bool space = std::iswspace(character) || character == 0x85 ||
                               character == 0xa0 || character == 0x2007 || character == 0x202f ||
                               (character >= 0x1c && character <= 0x1f);
            if (!in_word && !space) ++words;
            in_word = !space;
        }
    }
    if (!mbsinit(&state) && !in_word) ++words;

    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) fail("waitpid");
    }
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    std::cout << "Строк: " << lines << "\nСлов: " << words << "\nКод завершения: " << code << '\n';
    return code;
}

const std::array<const char*, 10> titles = {
    "Топ процессов по CPU", "Оперативная память", "Самые большие файлы",
    "Наблюдение за каталогом", "Резервная копия", "Сведения о системе",
    "Сеансы пользователей", "Лимит файловых дескрипторов", "Вывод на экран и в файл",
    "Подсчёт строк и слов"
};

void menu()
{
    for (std::size_t i = 0; i < titles.size(); ++i) std::cout << i + 1 << ". " << titles[i] << '\n';
}

int run(int task, const std::vector<std::string>& args, const fs::path& build_dir)
{
    const auto fixtures = build_dir.parent_path() / "fixtures";
    const auto sample = fixtures / "stdin.txt";
    const auto argument = [&](std::size_t i, const std::string& fallback) {
        return i < args.size() ? args[i] : fallback;
    };
    switch (task) {
    case 1:
        if (args.empty()) return cpu_top(1, false);
        if (args.size() == 1 && args[0] == "--repeat") return cpu_top(60, true);
        if (args.size() == 2 && args[0] == "--repeat") return cpu_top(number(args[1], 1), true);
        if (args.size() == 1) return cpu_top(number(args[0], 1), false);
        break;
    case 2:
        if (args.empty()) return memory();
        break;
    case 3:
        if (args.size() <= 2) return largest(argument(0, (fixtures / "largest").string()),
                                             number(argument(1, "2"), 1));
        break;
    case 4:
        if (args.size() == 1) return watch(args[0], false);
        if (args.empty()) {
            DemoDirectory demo(build_dir);
            return watch(demo.path, true);
        }
        break;
    case 5:
        if (args.empty()) return backup(fixtures / "backup-source.txt", build_dir / "backup");
        if (args.size() == 2) return backup(args[0], args[1]);
        break;
    case 6:
        if (args.empty()) return system_report();
        break;
    case 7:
        if (args.empty()) return demo_sessions(build_dir);
        if (args.size() == 1) return sessions(args[0] == "--current" ? _PATH_UTMPX : args[0]);
        break;
    case 8:
        if (args.empty()) return fd_limit(false, 64);
        if (args.size() == 1 && args[0] == "--full") return fd_limit(true, 0);
        if (args.size() == 1) return fd_limit(false, number(args[0], 4));
        break;
    case 9:
        if (args.empty()) {
            File source(open_file(sample, O_RDONLY));
            const auto output = build_dir / "output.txt";
            std::cerr << "Файл: " << output.string() << '\n';
            return tee(source.get(), output, false);
        }
        if (args.size() == 1) return tee(STDIN_FILENO, args[0], false);
        if (args.size() == 2 && args[0] == "-a") return tee(STDIN_FILENO, args[1], true);
        break;
    case 10:
        if (args.empty()) return count_output({"cat", sample.string()});
        if (args[0] != "--") return count_output(args);
        if (args.size() > 1) return count_output({args.begin() + 1, args.end()});
        break;
    }
    throw std::runtime_error("Проверь номер задания и аргументы по ./run --help");
}

int main(int argc, char* argv[])
{
    std::setlocale(LC_CTYPE, "C.UTF-8");
    try {
        if (argc == 2 && std::string(argv[1]) == "--help") {
            std::cout << "./run         Открыть меню\n"
                      << "./run НОМЕР   Запустить задание с готовыми данными\n"
                      << "./run 1 [СЕКУНДЫ | --repeat [СЕКУНДЫ]]\n"
                      << "./run 3 КАТАЛОГ [КОЛИЧЕСТВО]\n"
                      << "./run 4 КАТАЛОГ\n"
                      << "./run 5 ФАЙЛ КАТАЛОГ_КОПИИ\n"
                      << "./run 7 --current | ФАЙЛ_UTMP_ИЛИ_WTMP\n"
                      << "./run 8 ЛИМИТ | --full\n"
                      << "./run 9 [-a] ФАЙЛ < ВХОДНОЙ_ФАЙЛ\n"
                      << "./run 10 -- КОМАНДА [АРГУМЕНТЫ]\n\n";
            menu();
            return 0;
        }

        std::string choice;
        if (argc == 1) {
            menu();
            std::cout << "Номер задания (0 — выход): " << std::flush;
            if (!std::getline(std::cin, choice) || choice == "0") return 0;
        } else {
            choice = argv[1];
        }
        const auto build_dir = fs::read_symlink("/proc/self/exe").parent_path();
        return run(number(choice, 1), argc > 1 ? std::vector<std::string>(argv + 2, argv + argc)
                                               : std::vector<std::string>{}, build_dir);
    } catch (const std::exception& error) {
        std::cerr << "Ошибка: " << error.what() << '\n';
        return 1;
    }
}
