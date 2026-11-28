;;; gen-csubrs.el --- run under GNU Emacs: list true C primitives  -*- lexical-binding: t -*-
;; emacs -Q --batch -l tools/gen-csubrs.el OUT
;; One line per C primitive: NAME MIN MAX (MAX is a number, `many' or `unevalled').
;; Native-compiled Lisp functions are excluded (they have a defining file).
(let (out)
  (mapatoms
   (lambda (s)
     (when (and (fboundp s)
                (let ((f (symbol-function s)))
                  (and (subrp f) (not (native-comp-function-p f))
                       (eq (intern (subr-name f)) s))))
       (let ((a (func-arity s)))
         (push (format "%s %s %s" s (car a) (cdr a)) out)))))
  (with-temp-file (car command-line-args-left)
    (dolist (l (sort out #'string<)) (insert l "\n")))
  (setq command-line-args-left nil))
