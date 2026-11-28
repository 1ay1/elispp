;;; gen-uniprops.el --- run under GNU Emacs: dump Unicode character properties  -*- lexical-binding: t -*-
;; emacs -Q --batch -l tools/gen-uniprops.el OUT
;; Lines: PROP <TAB> FROM <TAB> TO <TAB> VALUE (readable literal) for maximal
;; runs of `equal' decoded values (via get-char-code-property, the public
;; API, so values are exactly what Lisp sees). Runs equal to the property's
;; "identity" default are omitted: nil, and for case/decomposition the char
;; itself (stored as the marker <self>).
(let ((out nil)
      (maxc (max-char t)))
  (dolist (entry char-code-property-alist)
    (let ((prop (car entry)))
      (unless (memq prop '(name old-name))
        (let ((c 0) start val)
          (while (<= c (1+ maxc))
            (let* ((raw (and (<= c maxc) (get-char-code-property c prop)))
                   (v (cond ((and (integerp raw) (= raw c)
                                  (memq prop '(uppercase lowercase titlecase mirroring paired-bracket)))
                             '<self>)
                            ((and (eq prop 'decomposition) (equal raw (list c))) '<self>)
                            (t raw))))
              (unless (and start (equal v val))
                (when (and start val)
                  (let ((print-escape-newlines t) (print-escape-control-characters t))
                    (push (format "%s\t%d\t%d\t%s" prop start (1- c)
                                  (if (eq val '<self>) "<self>" (prin1-to-string val)))
                          out)))
                (setq start c val v)))
            (setq c (1+ c)))))))
  (with-temp-file (car command-line-args-left)
    (dolist (l (nreverse out)) (insert l "\n")))
  (setq command-line-args-left nil))
