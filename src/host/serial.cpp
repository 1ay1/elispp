// host/serial.cpp — serial port processes (process.c make-serial-process,
// serial-process-configure; sysdep.c serial_open / serial_configure).
//
// The port's single fd is both the process's in and out fd, so the event
// loop reads it like a pipe. Configuration goes through termios and is
// recorded in the process contact (:speed :bytesize :parity :stopbits
// :flowcontrol :summary), which `process-contact' reports.
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include "host/process.hpp"
#include "prims/defun.hpp"

namespace el {

static Value call(Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); }
static Value var(Value s) {
  Value v = find_symbol_value(s);
  return v == Qunbound ? Qnil : v;
}
static Value pget(Value plist, Value k) { return call(Q<"plist-get">, {plist, k}); }
static bool pmember(Value plist, Value k) { return !nilp(call(Q<"plist-member">, {plist, k})); }
static Value pput(Value plist, Value k, Value v) { return call(Q<"plist-put">, {plist, k, v}); }

[[noreturn]] static void report_file_error(const char* what, Value data) {
  int e = errno;
  xsignal3(Qfile_error, make_string_auto(what), make_string_auto(strerror(e)), data);
}

static Value contact_list(Rest r) {
  if (r.n % 2) xsignal2(Qwrong_number_of_arguments, Q<"list">, make_fixnum(r.n));
  Value contact = Qnil;
  for (int64_t i = r.n; i-- > 0;) contact = cons(r[i], contact);
  return contact;
}

// sysdep.c convert_speed: map a baud rate to its Bnnn constant.
static speed_t convert_speed(int64_t speed) {
  static const struct { int64_t value; speed_t internal; } speeds[] = {
      {0, B0},         {50, B50},         {75, B75},         {110, B110},       {134, B134},
      {150, B150},     {200, B200},       {300, B300},       {600, B600},       {1200, B1200},
      {1800, B1800},   {2400, B2400},     {4800, B4800},     {9600, B9600},     {19200, B19200},
      {38400, B38400}, {57600, B57600},   {115200, B115200}, {230400, B230400},
#ifdef B460800   // the fast rates exist on Linux; elsewhere speed_t is the rate itself
      {460800, B460800},
      {500000, B500000}, {576000, B576000}, {921600, B921600}, {1000000, B1000000},
      {1152000, B1152000}, {1500000, B1500000}, {2000000, B2000000}, {2500000, B2500000},
      {3000000, B3000000}, {3500000, B3500000}, {4000000, B4000000},
#endif
  };
  for (auto& s : speeds)
    if (s.value == speed) return s.internal;
  return speed_t(speed);
}

static int64_t fixnum_arg(Value v) {
  if (!fixnump(v)) wrong_type(Q<"fixnump">, v);
  return xfixnum(v);
}

// sysdep.c serial_configure.
static void serial_configure(ProcObj* p, Value contact) {
  Value childp2 = call(Q<"copy-sequence">, {p->contact});
  GcRoot k1(childp2);
  char summary[4] = "???";
  termios attr;
  if (tcgetattr(p->out_fd, &attr) != 0) report_file_error("Failed tcgetattr", Qnil);
  cfmakeraw(&attr);
  attr.c_cflag |= CLOCAL | CREAD;

  auto pick = [&](const char* k) { Value kw = intern(k); return pmember(contact, kw) ? pget(contact, kw) : pget(p->contact, kw); };

  Value tem = pick(":speed");
  if (cfsetspeed(&attr, convert_speed(fixnum_arg(tem))) != 0) report_file_error("Failed cfsetspeed", tem);
  childp2 = pput(childp2, Q<":speed">, tem);

  tem = pick(":bytesize");
  if (nilp(tem)) tem = make_fixnum(8);
  int64_t bs = fixnum_arg(tem);
  if (bs != 7 && bs != 8) error(":bytesize must be nil (8), 7, or 8");
  summary[0] = char('0' + bs);
  attr.c_cflag &= ~CSIZE;
  attr.c_cflag |= bs == 7 ? CS7 : CS8;
  childp2 = pput(childp2, Q<":bytesize">, tem);

  tem = pick(":parity");
  if (!nilp(tem) && tem != Q<"even"> && tem != Q<"odd">) error(":parity must be nil (no parity), `even', or `odd'");
  attr.c_cflag &= ~(PARENB | PARODD);
  attr.c_iflag &= ~(IGNPAR | INPCK);
  if (nilp(tem)) {
    summary[1] = 'N';
  } else if (tem == Q<"even">) {
    summary[1] = 'E';
    attr.c_cflag |= PARENB;
    attr.c_iflag |= IGNPAR | INPCK;
  } else {
    summary[1] = 'O';
    attr.c_cflag |= PARENB | PARODD;
    attr.c_iflag |= IGNPAR | INPCK;
  }
  childp2 = pput(childp2, Q<":parity">, tem);

  tem = pick(":stopbits");
  if (nilp(tem)) tem = make_fixnum(1);
  int64_t sb = fixnum_arg(tem);
  if (sb != 1 && sb != 2) error(":stopbits must be nil (1 stopbit), 1, or 2");
  summary[2] = char('0' + sb);
  attr.c_cflag &= ~CSTOPB;
  if (sb == 2) attr.c_cflag |= CSTOPB;
  childp2 = pput(childp2, Q<":stopbits">, tem);

  tem = pick(":flowcontrol");
  if (!nilp(tem) && tem != Q<"hw"> && tem != Q<"sw">) error(":flowcontrol must be nil (no flowcontrol), `hw', or `sw'");
  attr.c_cflag &= ~CRTSCTS;
  attr.c_iflag &= ~(IXON | IXOFF);
  if (tem == Q<"hw">) attr.c_cflag |= CRTSCTS;
  else if (tem == Q<"sw">) attr.c_iflag |= IXON | IXOFF;
  childp2 = pput(childp2, Q<":flowcontrol">, tem);

  if (tcsetattr(p->out_fd, TCSANOW, &attr) != 0) report_file_error("Failed tcsetattr", Qnil);
  childp2 = pput(childp2, Q<":summary">, make_string_auto(summary));
  p->contact = childp2;
}

static Value serial_process_configure(Rest r) {
  Value contact = contact_list(r);
  GcRoot k(contact);
  Value proc = pget(contact, Q<":process">);
  if (nilp(proc)) proc = pget(contact, Q<":name">);
  if (nilp(proc)) proc = pget(contact, Q<":buffer">);
  if (nilp(proc)) proc = pget(contact, Q<":port">);
  if (nilp(proc)) proc = call(Q<"get-buffer-process">, {call(Q<"current-buffer">, {})});
  ProcObj* p = proc_of(proc);
  if (p->kind != ProcObj::Kind::Serial) error("Not a serial process");
  if (nilp(pget(p->contact, Q<":speed">))) return Qnil;
  serial_configure(p, contact);
  return Qnil;
}

static Value make_serial_process(Rest r) {
  if (r.n == 0) return Qnil;
  Value contact = contact_list(r);
  GcRoot k(contact);
  Value port = pget(contact, Q<":port">);
  if (nilp(port)) error("No port specified");
  if (!stringp(port)) wrong_type(Qstringp, port);
  if (!pmember(contact, Q<":speed">)) error(":speed not specified");
  if (!nilp(pget(contact, Q<":speed">))) fixnum_arg(pget(contact, Q<":speed">));
  Value name = pget(contact, Q<":name">);
  if (nilp(name)) name = port;
  if (!stringp(name)) wrong_type(Qstringp, name);

  // serial_open
  Value eport = call(Q<"expand-file-name">, {port});
  int fd = open(std::string(xstring(eport)->sv()).c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) report_file_error("Opening serial port", port);
  ioctl(fd, TIOCEXCL, nullptr);

  auto* p = new ProcObj;
  p->kind = ProcObj::Kind::Serial;
  p->name = unique_process_name(name);
  p->in_fd = p->out_fd = fd;
  p->pid = -1;
  p->reaped = true;
  Value buffer = pget(contact, Q<":buffer">);
  if (nilp(buffer)) buffer = name;
  p->buffer = call(Q<"get-buffer-create">, {buffer, Qnil});
  p->contact = contact;
  p->plist = call(Q<"copy-sequence">, {pget(contact, Q<":plist">)});
  p->sentinel = pget(contact, Q<":sentinel">);
  p->filter = pget(contact, Q<":filter">);
  p->query_on_exit = nilp(pget(contact, Q<":noquery">));
  Value proc = register_process(p);
  GcRoot kp(proc);
  if (!nilp(pget(contact, Q<":stop">))) p->status = ProcObj::St::Stop;
  init_process_mark(p);

  // Coding systems: :coding, coding-system-for-read/write, else none for
  // unibyte buffers (process.c Fmake_serial_process).
  Value tem = pget(contact, Q<":coding">);
  auto unibyte = [&] { return nilp(call(Q<"buffer-local-value">, {Q<"enable-multibyte-characters">, p->buffer})); };
  Value val = Qnil;
  if (!nilp(tem)) val = consp(tem) ? XCAR(tem) : tem;
  else if (!nilp(var(Q<"coding-system-for-read">))) val = var(Q<"coding-system-for-read">);
  else if (unibyte()) val = Qnil;
  p->coding = val;
  val = Qnil;
  if (!nilp(tem)) val = consp(tem) ? XCDR(tem) : tem;
  else if (!nilp(var(Q<"coding-system-for-write">))) val = var(Q<"coding-system-for-write">);
  else if (unibyte()) val = Qnil;
  p->encode_coding = val;
  p->inherit_coding = nilp(tem) && !nilp(var(Q<"inherit-process-coding-system">));

  try {
    serial_process_configure(r);
  } catch (...) {
    close(fd);
    p->in_fd = p->out_fd = -1;
    std::erase(process_table(), proc);
    throw;
  }
  return proc;
}

EL_INIT_PRIO(init_serial, 160) {
  DEFUN("make-serial-process", (Rest r) -> Value { return make_serial_process(r); });
  DEFUN("serial-process-configure", (Rest r) -> Value { return serial_process_configure(r); });
}

}  // namespace el
