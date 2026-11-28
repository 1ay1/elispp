;;; probe-load.el --- eval a file form-by-form, report the first failure  -*- lexical-binding: t -*-
;; Usage: elispp --eval '(setq probe-file "...")' -l tools/probe-load.el
(let ((buf (get-buffer-create " *probe*"))
      (n 0))
  (set-buffer buf)
  (insert-file-contents probe-file)
  (goto-char (point-min))
  (condition-case nil
      (while t
        (let ((form (read buf)))
          (setq n (1+ n))
          (condition-case e
              (eval form t)
            (error
             (message "form %d %S: %S" n
                      (if (consp form) (list (car form) (car-safe (cdr form))) form)
                      e)))))
    (end-of-file (message "done: %d forms" n))))
