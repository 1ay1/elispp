;;; gen-unidata.el --- run under GNU Emacs: dump character tables  -*- lexical-binding: t -*-
;; emacs -Q --batch -l tools/gen-unidata.el data/unidata.tsv
;;
;; Records, one per line, run-length encoded over the character range:
;;   D FROM TO DELTA     downcase(c) = c + DELTA for c in [FROM, TO]
;;   U FROM TO DELTA     upcase(c)   = c + DELTA
;;   W FROM TO WIDTH     char-width = WIDTH  (runs where WIDTH /= 1)
;;   S FROM TO CODE MATCH  standard syntax entry (CODE incl. flags; MATCH char or -1),
;;                         for runs whose entry is not plain word (2 . nil)
;; Only chars up to (max-char t) (Unicode) are scanned; raw bytes are fixed.

(defun gen-unidata--runs (tag fn default out)
  (let ((c 0) (maxc (max-char t)) start val)
    (while (<= c maxc)
      (let ((v (funcall fn c)))
        (cond ((and start (equal v val)))
              (t (when (and start (not (equal val default)))
                   (push (format "%s %d %d %d" tag start (1- c) val) out))
                 (setq start c val v))))
      (setq c (1+ c)))
    (when (and start (not (equal val default)))
      (push (format "%s %d %d %d" tag start maxc val) out))
    out))

(let ((out nil)
      (std (standard-syntax-table)))
  (setq out (gen-unidata--runs "D" (lambda (c) (- (downcase c) c)) 0 out))
  (setq out (gen-unidata--runs "U" (lambda (c) (- (upcase c) c)) 0 out))
  (setq out (gen-unidata--runs "W" #'char-width 1 out))
  (let ((c 0) (maxc (max-char t)) start val)
    (while (<= c (1+ maxc))
      (let ((v (and (<= c maxc)
                    (let ((e (aref std c))) (cons (car e) (if (cdr e) (cdr e) -1))))))
        (unless (and start (equal v val))
          (when (and start (not (equal val '(2 . -1))))
            (push (format "S %d %d %d %d" start (1- c) (car val) (cdr val)) out))
          (setq start c val v)))
      (setq c (1+ c))))
  (with-temp-file (car command-line-args-left)
    (dolist (l (nreverse out)) (insert l "\n")))
  (setq command-line-args-left nil))
