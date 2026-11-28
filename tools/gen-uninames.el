;;; gen-uninames.el --- run under GNU Emacs: dump Unicode names  -*- lexical-binding: t -*-
;; emacs -Q --batch -l tools/gen-uninames.el OUT
;; Lines: PROP <TAB> CODE(hex) <TAB> NAME, for props name and old-name.
;; Names of the form "PREFIX-<code hex>" (CJK ideographs etc.) are stored
;; as range lines "PROP <TAB> FROM-TO <TAB> PREFIX-" and regenerated.
(let ((out nil) (maxc (max-char t)))
  (dolist (prop '(name old-name))
    (let ((c 0) rs rp)
      (while (<= c (1+ maxc))
        (let* ((s (and (<= c maxc) (get-char-code-property c prop)))
               (suf (format "-%04X" c))
               (pre (and s (string-suffix-p suf s) (substring s 0 (- (length s) (length suf) -1)))))
          (when (and rs (not (and pre (equal pre rp))))
            (push (format "%s\t%X-%X\t%s" prop rs (1- c) rp) out)
            (setq rs nil))
          (cond (pre (unless rs (setq rs c rp pre)))
                (s (push (format "%s\t%X\t%s" prop c s) out))))
        (setq c (1+ c)))))
  (with-temp-file (car command-line-args-left)
    (set-buffer-file-coding-system 'utf-8-unix)
    (dolist (l (nreverse out)) (insert l "\n")))
  (setq command-line-args-left nil))
