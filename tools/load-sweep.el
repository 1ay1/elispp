;;; load-sweep.el --- try to `require' many Emacs libraries, report failures  -*- lexical-binding: t -*-
;; Usage: elispp --bootstrap -l tools/load-sweep.el  (prints "ok N fail M" + failures)
(defvar load-sweep-libs
  '(subr-x cl-lib cl-extra cl-seq cl-macs map seq ring rx thingatpt pcase gv
    ert json url-parse url-util url-vars mail-parse rfc822 mm-util
    calc-macs calendar cal-julian diary-lib time-date iso8601 parse-time
    org-macs outline imenu which-func hideshow treesit-placeholder
    eieio eieio-base eieio-core cl-print pp lisp-mnt package tabulated-list
    edebug bytecomp byte-opt cconv macroexp disass shortdoc
    text-property-search format-spec ansi-color xml dom shr-color sgml-mode
    css-mode js python ruby-mode sh-script c-ish-placeholder perl-mode
    elisp-mode lisp-mode scheme prolog-placeholder make-mode conf-mode
    compile grep comint shell term-placeholder eshell esh-mode em-ls
    project xref etags flymake eldoc tramp-compat files-x
    autorevert recentf savehist saveplace bookmark dired dired-x wdired
    ibuffer bs ido icomplete minibuf-eldef completion-preview
    erc-compat-placeholder smtpmail sendmail message-placeholder
    hl-line display-line-numbers whitespace paren elec-pair delsel
    simple-placeholder kmacro rect cua-base expand-region-placeholder
    vc vc-git vc-dir log-view diff diff-mode smerge-mode ediff
    timer-list profiler benchmark generator inline thunk iter-placeholder
    hierarchy wid-edit cus-edit custom-placeholder help-mode help-fns
    info-look apropos descr-text kinsoku mule-util ucs-normalize
    puny url-domsuf epg epa auth-source password-cache secrets-placeholder
    dbus-placeholder sqlite-mode-placeholder emoji transient
    so-long glasses subword cl-generic oclosure map-ynp ewoc))

(let ((ok 0) (fails nil))
  (dolist (lib load-sweep-libs)
    (unless (string-suffix-p "-placeholder" (symbol-name lib))
      (condition-case e
          (progn (require lib) (setq ok (1+ ok)))
        (error (push (cons lib e) fails)))))
  (princ (format "ok %d fail %d\n" ok (length fails)))
  (dolist (f (nreverse fails))
    (princ (format "  %-22s %s\n" (car f)
                   (let ((s (error-message-string (cdr f)))) (substring s 0 (min 110 (length s))))))))
