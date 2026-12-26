;;; elispp-loadup.el --- load Emacs's preloaded Lisp in loadup.el order  -*- lexical-binding: t -*-

;; Mirrors the order of lisp/loadup.el in GNU Emacs 31. Each file is loaded
;; with errors caught so the bootstrap degrades gracefully while primitives
;; are still being filled in; set `elispp-loadup-verbose' to see failures.

(defvar elispp-loadup-verbose (getenv-internal "ELISPP_LOADUP_VERBOSE"))
(defvar elispp-loadup-failures nil)

(defvar elispp-loadup-files
  '("emacs-lisp/debug-early" "emacs-lisp/byte-run" "emacs-lisp/backquote" "subr"
    "keymap" "version" "widget" "custom" "emacs-lisp/map-ynp"
    "international/mule" "international/mule-conf" "env" "format" "bindings"
    "window" "files" "emacs-lisp/macroexp" "emacs-lisp/pcase" "emacs-lisp/macroexp"
    "cus-face" "faces" "loaddefs" "button" "emacs-lisp/cl-preloaded"
    "emacs-lisp/oclosure" "obarray" "abbrev" "help" "jka-cmpr-hook" "epa-hook"
    "international/mule-cmds" "case-table" "international/characters" "composite"
    "language/chinese" "language/cyrillic" "language/indian" "language/sinhala"
    "language/english" "language/ethiopic" "language/european" "language/czech"
    "language/slovak" "language/romanian" "language/greek" "language/hebrew"
    "international/cp51932" "international/eucjp-ms" "language/japanese"
    "language/korean" "language/lao" "language/tai-viet" "language/thai"
    "language/tibetan" "language/vietnamese" "language/misc-lang" "language/utf-8-lang"
    "language/georgian" "language/khmer" "language/burmese" "language/cham"
    "language/philippine" "language/indonesian"
    "indent" "emacs-lisp/cl-generic" "simple" "emacs-lisp/seq" "emacs-lisp/nadvice"
    "minibuffer" "frame" "startup" "term/tty-colors" "font-core"
    "emacs-lisp/syntax" "font-lock" "jit-lock" "mouse" "select" "emacs-lisp/timer"
    "emacs-lisp/easymenu" "isearch" "rfn-eshadow" "menu-bar" "tab-bar"
    "emacs-lisp/lisp" "textmodes/page" "register" "textmodes/paragraphs"
    "progmodes/prog-mode" "emacs-lisp/lisp-mode" "textmodes/text-mode"
    "textmodes/fill" "newcomment" "replace" "emacs-lisp/tabulated-list" "buff-menu"
    "progmodes/elisp-mode" "emacs-lisp/float-sup" "vc/vc-hooks" "vc/ediff-hook"
    "uniquify" "electric" "paren" "emacs-lisp/shorthands" "emacs-lisp/eldoc"
    "emacs-lisp/cconv" (cus-start) "tooltip" "international/iso-transl" "emacs-lisp/rmc"
    ;; what loadup.el adds in an Emacs built for a window system, which is the
    ;; Emacs every init.el and package is written against: `scroll-bar-mode',
    ;; `fringe-mode', `mouse-wheel-up-event', `image-property' are there before
    ;; anything is loaded
    "emacs-lisp/regexp-opt" "mwheel" "scroll-bar" "fringe" "image" "dnd" "tool-bar" "touch-screen"))

;; loadup.el: (dlet ((cus-start--preload t)) (load "cus-start")), which
;; gives the C variables their custom types and standard-value.
(defvar cus-start--preload)

(defvar macroexp--pending-eager-loads)

;; Loading sources (not .elc) means `eval-when-compile' bodies run at load
;; time and can pull in macroexp before pcase exists. loadup.el's own answer
;; for source bootstraps is to skip eager expansion; elispp's compiler
;; expands macros itself, so nothing is lost.
;; Load messages from nested loads (loaddefs loads theme-loaddefs.el) went to
;; the dump log in Emacs, never to a running session.
(let ((macroexp--pending-eager-loads '(skip))
      ;; Emacs's dumped image holds preloaded doc strings as strings (also in
      ;; nested closures, which bytecomp copies into .elc files when inlining),
      ;; not as lazy (FILE . POS) references.
      (load-force-doc-strings t)
      (inhibit-message (not elispp-loadup-verbose))
      (message-log-max (and elispp-loadup-verbose message-log-max)))
  (dolist (f elispp-loadup-files)
    (condition-case err
        (if (equal f '(cus-start))
            (let ((cus-start--preload t) (dump-mode "pdump")) (load "cus-start" nil t))
          (load f nil t))
      (error
       (push (cons f err) elispp-loadup-failures)
       (when elispp-loadup-verbose
         (message "loadup: %s: %s" f (error-message-string err)))))))

(setq elispp-loadup-failures (nreverse elispp-loadup-failures))

;; loadup.el: source files are loaded through `load-with-code-conversion'
;; (decoding, `lexical-binding' default and its warning, load messages).
(when (fboundp 'load-with-code-conversion)
  (setq load-source-file-function #'load-with-code-conversion))

;; loadup.el: attach etc/DOC offsets to C primitives and variables.
(condition-case err
    (Snarf-documentation "DOC")
  (error (push (cons "Snarf-documentation" err) elispp-loadup-failures)))

;; startup.el's `command-line' registers the default TTY colors.
(when (fboundp 'tty-register-default-colors)
  (condition-case err (tty-register-default-colors)
    (error (push (cons "tty-colors" err) elispp-loadup-failures))))

;; startup.el's `command-line': variables whose standard value depends on
;; the runtime context (`custom-initialize-delay') stay unbound until now.
;; Re-evaluate them in load order, then flip the list to t so later
;; defcustoms initialize immediately (bug#47072), exactly as Emacs does.
(when (listp custom-delayed-init-variables)
  (dolist (var (reverse custom-delayed-init-variables))
    (condition-case err
        (custom-reevaluate-setting var)
      (error
       (push (cons (format "delayed-init %s" var) err) elispp-loadup-failures)))))
(setq custom-delayed-init-variables t)
