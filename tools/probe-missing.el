;;; probe-missing.el --- list C primitives/vars the loadup files need  -*- lexical-binding: t -*-
;; Evaluates each loadup file form-by-form; collects void-function /
;; void-variable symbols that are not defined in any Lisp file seen so far.
(defvar macroexp--pending-eager-loads)
(defvar probe-missing-fns nil)
(defvar probe-missing-vars nil)
(defvar probe-other nil)

(defun probe--file (f)
  (let ((path (or (locate-file-internal f load-path '(".el.gz" ".el"))
                  (error "no file %s" f)))
        (buf (get-buffer-create " *probe-missing*")))
    (with-current-buffer buf
      (erase-buffer)
      (insert-file-contents path)
      (goto-char (point-min))
      (let ((load-file-name path) (lexical-binding t))
        (condition-case nil
            (while t
              (let ((form (read buf)))
                (condition-case e
                    (eval form t)
                  (void-function (cl--pushnew-p (cadr e) 'probe-missing-fns))
                  (void-variable (cl--pushnew-p (cadr e) 'probe-missing-vars))
                  (error (push (list f (car-safe form) (car-safe (cdr-safe form)) e) probe-other)))))
          (end-of-file nil))))))

(defun cl--pushnew-p (x var)
  (unless (memq x (symbol-value var)) (set var (cons x (symbol-value var)))))

(let ((macroexp--pending-eager-loads '(skip)))
  (dolist (f (cdr (member "subr" elispp-loadup-files)))
    (condition-case e (probe--file f)
      (error (push (list f 'FILE e) probe-other)))))

(princ (format "FUNCTIONS %d:\n%S\n\nVARIABLES %d:\n%S\n\nOTHER %d:\n"
               (length probe-missing-fns) (reverse probe-missing-fns)
               (length probe-missing-vars) (reverse probe-missing-vars)
               (length probe-other)))
(dolist (o (reverse probe-other)) (princ (format "  %S\n" o)))
