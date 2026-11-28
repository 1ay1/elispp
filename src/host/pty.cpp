// host/pty.cpp — pseudo-terminal allocation for make-process
// :connection-type pty, configured like sysdep.c child_setup_tty.
#include <fcntl.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include "host/process.hpp"

namespace el {

int open_pty(std::string& slave) {
  int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (m < 0) return -1;
  if (grantpt(m) != 0 || unlockpt(m) != 0) { close(m); return -1; }
  char buf[128];
  if (ptsname_r(m, buf, sizeof buf) != 0) { close(m); return -1; }
  slave = buf;
  // child_setup_tty: no echo, no CR/NL mangling, signals enabled, ^D is EOF.
  int s = open(buf, O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (s >= 0) {
    termios t;
    if (tcgetattr(s, &t) == 0) {
      t.c_lflag &= ~(ECHO | ECHOE | ECHOK | ECHONL);
      t.c_lflag |= ISIG | ICANON;
      t.c_iflag &= ~(ICRNL | INLCR | IGNCR | ISTRIP);
      t.c_oflag &= ~(ONLCR | OCRNL | TAB3);
      t.c_oflag |= OPOST;
      t.c_cc[VEOF] = 4;
      t.c_cc[VERASE] = 0x7f;
      t.c_cc[VINTR] = 3;
      tcsetattr(s, TCSANOW, &t);
    }
    winsize ws{24, 80, 0, 0};   // Emacs gives children a default window size
    ioctl(s, TIOCSWINSZ, &ws);
    close(s);
  }
  return m;
}

}  // namespace el
