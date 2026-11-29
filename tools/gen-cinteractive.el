;;; gen-cinteractive.el --- run under GNU Emacs: interactive specs of C primitives  -*- lexical-binding: t -*-
;; emacs -Q --batch -l tools/gen-cinteractive.el OUT
;; One line per interactive C primitive: NAME then the printed spec
;; (a string, or a Lisp form), readable with `read'.
(let (out)
  (mapatoms
   (lambda (s)
     (when (and (fboundp s)
                (let ((f (symbol-function s)))
                  (and (subrp f) (not (native-comp-function-p f))
                       (eq (intern (subr-name f)) s)))
                (commandp s))
       (let ((print-escape-newlines t) (print-escape-control-characters t)
             (print-length nil) (print-level nil))
         (push (format "%s %S" s (cadr (interactive-form s))) out)))))
  (with-temp-file (car command-line-args-left)
    (dolist (l (sort out #'string<)) (insert l "\n")))
  (setq command-line-args-left nil))
