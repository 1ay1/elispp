;;; gen-cvars.el --- run under GNU Emacs: emit C-defined variables and primitives  -*- lexical-binding: t -*-
;; emacs -Q --batch -l tools/gen-cvars.el OUT-CVARS OUT-SUBRS
;;
;; OUT-CVARS: lines "NAME\tLITERAL" for every variable defined in C (no
;;   defining Lisp file), with its value as of `emacs -Q --batch` startup.
;;   LITERAL is readable Lisp, or one of the markers
;;     <char-table PURPOSE>  <keymap>  <hash-table TEST>  <unbound>  <opaque>
;; OUT-SUBRS: lines "NAME\tMIN\tMAX" for every primitive function.

(defun gen-cvars--readable-p (v depth)
  (cond ((> depth 6) nil)
        ((or (null v) (eq v t) (numberp v) (stringp v)) t)
        ((symbolp v) (not (string-empty-p (symbol-name v))))
        ((consp v)
         (and (proper-list-p v) (< (length v) 200)
              (let ((ok t)) (dolist (x v) (unless (gen-cvars--readable-p x (1+ depth)) (setq ok nil))) ok)))
        ((and (vectorp v) (< (length v) 64))
         (let ((ok t)) (mapc (lambda (x) (unless (gen-cvars--readable-p x (1+ depth)) (setq ok nil))) v) ok))
        (t nil)))

(defun gen-cvars--literal (v)
  (cond ((keymapp v) "<keymap>")
        ((char-table-p v) (format "<char-table %s %s>" (char-table-subtype v)
                                  (or (get (char-table-subtype v) 'char-table-extra-slots) 0)))
        ((hash-table-p v) (format "<hash-table %s>" (hash-table-test v)))
        ((stringp v) (prin1-to-string (substring-no-properties v)))
        ((gen-cvars--readable-p v 0)
         (let ((print-escape-newlines t) (print-escape-control-characters t)) (prin1-to-string v)))
        (t "<opaque>")))

;; Values that depend on the machine or the session are left to the engine.
(defconst gen-cvars--skip
  '(load-path command-line-args command-line-args-left process-environment exec-path
    invocation-directory invocation-name installation-directory default-directory
    system-name emacs-build-time emacs-build-number data-directory doc-directory
    exec-directory source-directory user-full-name user-login-name user-real-login-name
    load-history features obarray current-load-list load-file-name load-true-file-name
    load-in-progress values standard-output standard-input noninteractive
    emacs-version emacs-major-version emacs-minor-version system-configuration
    system-configuration-options system-configuration-features emacs-pid
    gcs-done gc-elapsed cons-cells-consed floats-consed vector-cells-consed
    symbols-consed string-chars-consed intervals-consed strings-consed
    memory-full purify-flag max-lisp-eval-depth lexical-binding
    shell-file-name temporary-file-directory
    initial-environment path-separator report-emacs-bug-address))

(defun gen-cvars--kind (s)
  "Return \"int\", \"bool\" or \"lisp\" for C variable S, probing like DEFVAR_* do."
  (cond ((memq s byte-boolean-vars) "bool")
        ((and (integerp (default-value s))
              (condition-case nil
                  (let ((v (default-value s)))
                    (set-default s 1.5)
                    (set-default s v)
                    nil)
                (wrong-type-argument t)
                (error nil)))
         "int")
        ((let ((v (default-value s)))
           (condition-case nil
               (progn (makunbound s) (set-default s v) nil)
             (error (ignore-errors (set-default s v)) t)))
         "fwd")
        (t "lisp")))

(let ((vars nil) (subrs nil))
  (mapatoms
   (lambda (s)
     (when (and (special-variable-p s) (boundp s) (not (memq s gen-cvars--skip))
                (not (keywordp s)) (null (symbol-file s 'defvar))
                (not (string-prefix-p "gen-cvars-" (symbol-name s))))
       (push s vars))
     (when (and (fboundp s) (subrp (symbol-function s))
                (not (special-form-p s)))
       (push s subrs))))
  (setq vars (sort vars #'string<) subrs (sort subrs #'string<))
  (with-temp-file (nth 0 command-line-args-left)
    (dolist (s vars)
      (let ((kind (gen-cvars--kind s)))
        (insert (symbol-name s) "\t"
                (gen-cvars--literal (default-value s))
                (if (equal kind "lisp") "" (concat "\t" kind)) "\n"))))
  (with-temp-file (nth 1 command-line-args-left)
    (dolist (s subrs)
      (let ((a (func-arity s)))
        (insert (format "%s\t%s\t%s\n" s (car a) (cdr a))))))
  (setq command-line-args-left nil))
