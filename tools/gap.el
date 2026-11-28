;;; gap.el --- report GNU Emacs C primitives elispp lacks  -*- lexical-binding: t -*-
;; Usage: elispp --bootstrap -l tools/gap.el   (reads data/csubrs.txt)
;; Prints one missing primitive per line, grouped by the C file prefix guess.
(let ((missing nil) (total 0))
  (with-temp-buffer
    (insert-file-contents (expand-file-name "data/csubrs.txt"))
    (goto-char (point-min))
    (while (not (eobp))
      (let ((name (car (split-string (buffer-substring (line-beginning-position) (line-end-position))))))
        (when name
          (setq total (1+ total))
          (unless (fboundp (intern name)) (push name missing))))
      (forward-line 1)))
  (setq missing (sort missing #'string<))
  (princ (format "missing %d of %d\n" (length missing) total))
  (dolist (m missing) (princ m) (terpri)))
