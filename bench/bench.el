;;; bench.el --- micro benchmarks runnable on GNU Emacs and elispp  -*- lexical-binding: t -*-
;; Uses only primitives + defalias so it needs no bootstrap.
;; Usage: (bench-run MODE) where MODE labels the output.

(defalias 'bench-fib
  #'(lambda (n) (if (< n 2) n (+ (bench-fib (- n 1)) (bench-fib (- n 2))))))

(defalias 'bench-loop
  #'(lambda (n)
      (let ((i 0) (s 0))
        (while (< i n)
          (setq s (+ s (* i 2)))
          (setq i (1+ i)))
        s)))

(defalias 'bench-cons
  #'(lambda (n)
      (let ((total 0) (k 0))
        (while (< k 20)
          (let ((l nil) (i 0))
            (while (< i n) (setq l (cons i l)) (setq i (1+ i)))
            (setq total (+ total (length (nreverse l)))))
          (setq k (1+ k)))
        total)))

(defalias 'bench-closure
  #'(lambda (n)
      (let ((acc 0)
            (add (let ((k 3)) #'(lambda (x) (+ x k)))))
        (let ((i 0))
          (while (< i n)
            (setq acc (funcall add acc))
            (setq i (1+ i))))
        acc)))

(defalias 'bench-mapcar
  #'(lambda (n)
      (let ((l (number-sequence-prim 0 1000)) (s 0) (i 0))
        (while (< i n)
          (setq s (+ s (length (mapcar #'(lambda (x) (* x x)) l))))
          (setq i (1+ i)))
        s)))

(defalias 'number-sequence-prim
  #'(lambda (a b) (let ((l nil)) (while (<= a b) (setq l (cons b l)) (setq b (1- b))) l)))

(defvar bench-dyn-var 0)
(defalias 'bench-dynbind
  #'(lambda (n)
      (let ((i 0) (s 0))
        (while (< i n)
          (let ((bench-dyn-var i))
            (setq s (+ s (bench-read-dyn))))
          (setq i (1+ i)))
        s)))
(defalias 'bench-read-dyn #'(lambda () bench-dyn-var))

(defalias 'bench-hash
  #'(lambda (n)
      (let ((h (make-hash-table :test 'equal)) (i 0) (hits 0))
        (while (< i n)
          (puthash (number-to-string (% i 1000)) i h)
          (setq i (1+ i)))
        (setq i 0)
        (while (< i n)
          (if (gethash (number-to-string (% i 1000)) h) (setq hits (1+ hits)))
          (setq i (1+ i)))
        hits)))

(defalias 'bench-time
  #'(lambda (name fn arg)
      (garbage-collect)
      (let* ((t0 (float-time))
             (r (funcall fn arg))
             (dt (- (float-time) t0)))
        (princ (format "%-10s %8.3f s   (%S)\n" name dt r)))))

(defalias 'bench-run
  #'(lambda (mode)
      (princ (format "== %s ==\n" mode))
      (bench-time "fib(30)" 'bench-fib 30)
      (bench-time "loop" 'bench-loop 20000000)
      (bench-time "cons" 'bench-cons 500000)
      (bench-time "closure" 'bench-closure 10000000)
      (bench-time "mapcar" 'bench-mapcar 5000)
      (bench-time "dynbind" 'bench-dynbind 5000000)
      (bench-time "hash" 'bench-hash 1000000)))
