;;; driver.el --- evaluate each form of $ELTEST and print its value -*- lexical-binding: t -*-
;; Runs identically under GNU Emacs and elispp; outputs are diffed.
;; Uses only C primitives so it works before subr.el is loaded.
(let ((buf (get-buffer-create " *eltest*")))
  (set-buffer buf)
  (insert-file-contents (getenv-internal "ELTEST"))
  (goto-char (point-min))
  (condition-case nil
      (while t
        (let ((form (read buf)))
          (prin1 (condition-case e (eval form t) (error (list 'ERR e))))
          (terpri)))
    (end-of-file nil)))
