;;; Tree-sitter: a tree of a text changed in many places is the one of that text read anew.
;;; (Needs a JavaScript grammar: one of ~/.emacs.d/tree-sitter, or of $ELISPP_GRAMMARS; else the two engines agree on `none'.)
(progn (require 'treesit)
       (setq treesit-extra-load-path (delq nil (list (getenv "ELISPP_GRAMMARS"))) undo-outer-limit nil)
       (defun tt-tree () (treesit-node-string (treesit-buffer-root-node)))
       (defun tt-same ()
         (let ((tree (tt-tree)) (text (buffer-string)))
           (with-temp-buffer (insert text) (treesit-parser-create 'javascript) (equal tree (tt-tree)))))
       (defun tt-after (change)
         (if (not (treesit-language-available-p 'javascript)) 'none
           (with-temp-buffer
             (dotimes (i 600) (insert (format "  const item%d = handle(request, %d); // ünfo\n" i i)))
             (buffer-enable-undo) (treesit-parser-create 'javascript) (tt-tree) (undo-boundary)
             (funcall change)
             (list (tt-same) (progn (goto-char 100) (insert " ") (tt-same)) (length (tt-tree)))))))
(tt-after (lambda () (reverse-region (point-min) (point-max)) (undo-boundary) (dotimes (_ 3) (primitive-undo 1 (cdr buffer-undo-list)) (undo-boundary))))
(tt-after (lambda () (goto-char 1) (while (search-forward "handle" nil t) (replace-match "give" t t))))
(tt-after (lambda () (goto-char 1) (while (search-forward ";" nil t) (replace-match "\n" t t))))
(tt-after (lambda () (goto-char 1) (dotimes (_ 200) (insert "/* ü */") (forward-line 2))))
(tt-after (lambda () (let ((n (treesit-node-child (treesit-buffer-root-node) 3)))
                       (goto-char 1) (while (not (eobp)) (insert "x = 1;") (forward-line 1))
                       (treesit-buffer-root-node)
                       (condition-case e (treesit-node-type n) (error (insert (format "// %s\n" (car e))))))))
;; a query that asks about each comment's text leaves no markers behind
(if (not (treesit-language-available-p 'javascript)) 'none
  (with-temp-buffer
    (dotimes (i 400) (insert (format "f(%d); // INFO %d\n" i i)))
    (treesit-parser-create 'javascript)
    (goto-char 1) (search-forward "INFO")
    (list (length (treesit-query-capture 'javascript '(((comment) @c (:match "INFO" @c)))))
          (if (fboundp 'elispp--marker-count) (< (elispp--marker-count) 50) t))))
