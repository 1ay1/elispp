;; A big file read (in pieces, side by side: core/parallel.hpp) is what it is read whole:
;; text, coding and line endings, wherever in it the odd character lies.
(defvar bf-file (make-temp-file "bf"))
(defun bf-read (bytes &optional coding)
  (let ((coding-system-for-write 'no-conversion)) (write-region bytes nil bf-file nil 'quiet))
  (with-temp-buffer
    (let ((coding-system-for-read coding)) (insert-file-contents bf-file))
    (list (buffer-size) last-coding-system-used (count-lines 1 (point-max)) (point)
          (md5 (encode-coding-string (buffer-substring-no-properties 1 (point-max)) 'utf-8-emacs-unix)))))
(defun bf-lines (n line) (let (out) (dotimes (_ n) (push line out)) (apply #'concat out)))
(defvar bf-plain (bf-lines 120000 "a line of nothing but plain text, as most are\n"))   ; 5.5 MB
(bf-read bf-plain)
(bf-read (concat bf-plain "no end"))
(bf-read (bf-lines 90000 (encode-coding-string "é, 日本 and \U0001f600: characters of every length, cut anywhere\n" 'utf-8)))
;; one odd byte in the middle, near the end, at the very end: not UTF-8, or a sequence cut short
(mapcar (lambda (at) (bf-read (concat (substring bf-plain 0 at) "\377" (substring bf-plain at)))) (list 0 2760000 (1- (length bf-plain)) (length bf-plain)))
(bf-read (concat bf-plain "\303"))
(mapcar (lambda (at) (bf-read (concat (substring bf-plain 0 at) "\303\251" (substring bf-plain at)))) (list 690000 2760000 (length bf-plain)))
;; short ones that stop in a character: UTF-8 up to there
(mapcar (lambda (s) (bf-read (apply #'unibyte-string s)))
        '((97 192) (97 226 130) (97 240 159 152) (97 255) (97 128) (97 195 195) (195 169 128) (195 169 128 128) (97 13 10 195) (97 0 195) (97 27 91 49 109 195) (97 195 98) (195) (97 195 10)))
;; line ends of another kind, all of them or one; an escape, a NUL
(bf-read (bf-lines 120000 "a line of nothing but plain text, as most are\r\n"))
(bf-read (concat bf-plain "one\r\n"))
(bf-read (concat bf-plain "\e[31mred\n"))
(bf-read (concat bf-plain "\0\n"))
;; told which, and bytes as they are
(bf-read (concat bf-plain "\351\n") 'latin-1)
(bf-read (concat bf-plain (encode-coding-string "é\n" 'utf-8)) 'utf-8-unix)
(bf-read (concat bf-plain "\377\n") 'no-conversion)
;; into a buffer that has text, at point
(with-temp-buffer (insert "before after") (goto-char 8) (list (cadr (insert-file-contents bf-file)) (point) (buffer-substring 1 20) (buffer-substring (- (point-max) 8) (point-max))))
;; past 8 MB it is known plain from the reading: one odd character at each end and inside, each kind
(let ((big (concat bf-plain bf-plain)))
  (list (bf-read big) (bf-read big 'utf-8-dos) (bf-read big 'latin-1) (bf-read big 'no-conversion) (bf-read big 'raw-text)
        (mapcar (lambda (odd) (mapcar (lambda (at) (bf-read (concat (substring big 0 at) odd (substring big at)))) (list 0 5600000 (length big))))
                '("\377" "\303\251" "\r\n" "\0" "\n\e[31m"))))
;; a text of ASCII (a byte a character) that gets a character that is not, and loses it again
(mapcar (lambda (c)
          (with-temp-buffer
            (insert bf-plain)
            (goto-char 2000000) (insert c "\n") (goto-char 1000) (insert "x" c)
            (subst-char-in-region 1 90 ?a ?b) (condition-case nil (subst-char-in-region 1 90 ?b c) (error (insert "no")))
            (list (buffer-size) (point) (line-number-at-pos (point-max)) (md5 (encode-coding-string (buffer-string) 'utf-8-emacs-unix))
                  (progn (goto-char 1) (search-forward (string c) nil t)) (progn (goto-char (point-max)) (re-search-backward "[^[:ascii:]]" nil t))
                  (progn (erase-buffer) (insert "plain") (buffer-string)))))
        '(?b ?\u00e9 ?\u65e5 ?\U0001f600 ?\x3fffff))
(progn (delete-file bf-file) (file-exists-p bf-file))
