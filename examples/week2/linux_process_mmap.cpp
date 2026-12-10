#include <fcntl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

extern char** environ;
namespace {
void Require(bool condition, const char* operation) {
  if (!condition) {
    std::cerr << operation << " failed: " << std::strerror(errno) << '\n';
    std::exit(1);
  }
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string(argv[1]) == "--exec-child") return 0;
  int fds[2];
  Require(pipe(fds) == 0, "pipe");
  int private_value = 7;
  const pid_t child = fork();
  Require(child >= 0, "fork");
  if (child == 0) {
    close(fds[0]);
    private_value = 99;
    if (write(fds[1], &private_value, sizeof(private_value)) !=
        static_cast<ssize_t>(sizeof(private_value)))
      _exit(1);
    close(fds[1]);
    char name[] = "linux_process_mmap";
    char flag[] = "--exec-child";
    char* arguments[] = {name, flag, nullptr};
    execve("/proc/self/exe", arguments, environ);
    _exit(127);
  }
  Require(close(fds[1]) == 0, "close pipe writer");
  int child_value = 0;
  Require(read(fds[0], &child_value, sizeof(child_value)) ==
              static_cast<ssize_t>(sizeof(child_value)),
          "read pipe");
  Require(close(fds[0]) == 0, "close pipe reader");
  int status = 0;
  Require(waitpid(child, &status, 0) == child, "waitpid");
  Require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "exec child");
  Require(private_value == 7 && child_value == 99, "fork address isolation");

  char path[] = "/tmp/miniaccel-week2-XXXXXX";
  const int fd = mkstemp(path);
  Require(fd >= 0, "mkstemp");
  Require(unlink(path) == 0, "unlink");
  const long page_size = sysconf(_SC_PAGESIZE);
  Require(page_size > 0, "sysconf");
  Require(ftruncate(fd, page_size) == 0, "ftruncate");
  auto* shared = static_cast<char*>(
      mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
  Require(shared != MAP_FAILED, "mmap shared");
  shared[0] = 'S';
  Require(msync(shared, page_size, MS_SYNC) == 0, "msync");
  char disk = 0;
  Require(pread(fd, &disk, 1, 0) == 1 && disk == 'S', "shared mapping");
  auto* private_map = static_cast<char*>(
      mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
  Require(private_map != MAP_FAILED, "mmap private");
  private_map[0] = 'P';
  Require(pread(fd, &disk, 1, 0) == 1 && disk == 'S', "private mapping");
  Require(munmap(private_map, page_size) == 0, "munmap private");
  Require(munmap(shared, page_size) == 0, "munmap shared");
  Require(close(fd) == 0, "close file");
  std::cout << "fork/execve/waitpid and file mmap experiment passed\n";
  return 0;
}
