// Inert PTY endpoint. No shell, command execution, provider, or network.
// The integration suite copies this binary into its private test directory.
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <termios.h>
#include <unistd.h>

int main(int argc, char **) {
  if (argc != 1 || access("fixture-only", F_OK) || !isatty(STDIN_FILENO))
    return 1;
  termios tty{};
  if (tcgetattr(STDIN_FILENO, &tty))
    return 2;
  cfmakeraw(&tty);
  if (tcsetattr(STDIN_FILENO, TCSANOW, &tty))
    return 3;
  // The test profile copies this binary under exactly one harness name.
  const std::string harness = !access("agy", X_OK) ? "agy" :
                              !access("claude", X_OK) ? "claude" : "codex";
  std::string prompt = "\033[?25h\033[2J";
  prompt += access("unbracketed", F_OK) ? "\033[?2004h" : "\033[?2004l";
  if (harness == "agy")
    prompt += "\033[18;1H────────────\033[19;1H> \033[20;1H────────────"
              "\033[21;1H? for shortcuts             model\033[19;3H";
  else if (harness == "claude")
    prompt += "\033[26;1H────────────\033[27;1H❯\u00a0\033[28;1H────────────"
              "\033[29;1H  shortcuts\033[27;3H";
  else
    prompt += "\033[26;1H----------\033[27;1H› \033[28;1H----------"
              "\033[29;1H? for shortcuts\033[27;3H";
  if (!access("draft", F_OK))
    prompt += "UNSENT";
  if (write(1, prompt.data(), prompt.size()) != ssize_t(prompt.size()))
    return 4;
  int out = open("received", O_WRONLY | O_EXCL | O_CREAT | O_CLOEXEC, 0600);
  if (out < 0)
    return 5;
  unsigned seq = 20;
  for (int i = 0; i < 400 && access("stop", F_OK); ++i) {
    pollfd p{STDIN_FILENO, POLLIN, 0};
    if (poll(&p, 1, 50) <= 0)
      continue;
    char bytes[4096];
    auto n = read(STDIN_FILENO, bytes, sizeof(bytes));
    if (n <= 0 || write(out, bytes, n) != n)
      return 6;
    // Both transitions in one PTY read. The agent watch must retain them.
    const std::string events =
        "\033]7501;state=working;harness=" + harness + ";seq=" + std::to_string(seq + 1) +
        "\007\033]7501;state=idle;harness=" + harness + ";seq=" +
        std::to_string(seq + 2) + "\007";
    seq += 2;
    if (write(1, events.data(), events.size()) != ssize_t(events.size()))
      return 7;
  }
  close(out);
  return 0;
}
