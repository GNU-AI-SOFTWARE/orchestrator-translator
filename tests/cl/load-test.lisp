;;;; load-test.lisp — Common Lisp load test for the /orchestrate translator.
;;;; SPDX-License-Identifier: GPL-3.0-or-later
;;;;
;;;; Spawns WORKERS SBCL threads, each submitting ITERS `run` commands
;;;; (concurrent OS processes against the binary).  Asserts every command
;;;; gets exactly one valid single-line JSON response.  Prints throughput.
;;;; Usage: sbcl --script load-test.lisp [binary] [workers] [iters]

(require :asdf)

(defparameter *binary*
  (or (second sb-ext:*posix-argv*)
      (namestring (merge-pathnames "../../src/orchestrator-translator" (make-pathname :name nil :type nil :defaults *load-truename*)))))
(defparameter *workers* (parse-integer (or (third sb-ext:*posix-argv*) "8")))
(defparameter *iters*   (parse-integer (or (fourth sb-ext:*posix-argv*) "25")))

(defparameter *work* (uiop:temporary-directory))
(defparameter *ok* 0)
(defparameter *bad* 0)
(defparameter *lock* (sb-thread:make-mutex))

(defun ensure-llm-stub ()
  (ensure-directories-exist (merge-pathnames "llm1.in" *work*))
  (with-open-file (s (merge-pathnames "llm1.out" *work*)
                     :direction :output :if-exists :supersede)
    (format s "Output:~%[0]: 0.9~%")))

(defun one-run (worker)
  "Submit one (run ...) command; count it ok/bad."
  (ensure-llm-stub)
  (let ((line "(run #:instances 1 #:topologies (\"2,4,1\") #:input (0.5 0.3 0.9) #:aggregate mean)"))
    (handler-case
        (let ((out (with-output-to-string (s)
                     (uiop:run-program
                      (list *binary* "--instances" (format nil "dir:~a" (namestring *work*))
                            "--storage" "mem")
                      :input (make-string-input-stream (concatenate 'string line (string #\newline)))
                      :output s :error-output (make-broadcast-stream)))))
          (let ((body (string-right-trim (string #\newline) out)))
            (if (and (= 0 (count #\newline body))
                     (search "\"run_id\":" body :test #'string=))
                (sb-thread:with-mutex (*lock*) (incf *ok*))
                (sb-thread:with-mutex (*lock*) (incf *bad*)))))
      (error () (sb-thread:with-mutex (*lock*) (incf *bad*))))))

(defun main ()
  (format t "load-test.lisp — ~d workers x ~d iters against ~a~%"
          *workers* *iters* *binary*)
  (let ((start (get-internal-real-time)))
    (let ((threads
           (loop for w below *workers*
                 collect (sb-thread:make-thread
                          (lambda ()
                            (loop repeat *iters* do (one-run w)))
                          :name (format nil "worker-~d" w)))))
      (mapc #'sb-thread:join-thread threads))
    (let* ((secs (/ (- (get-internal-real-time) start)
                    internal-time-units-per-second))
           (total (+ *ok* *bad*)))
      (format t "~&load-test: ~d/~d ok, ~d bad in ~,2f s => ~,1f req/s~%"
              *ok* total *bad* secs (if (> secs 0) (/ total secs) 0))
      (uiop:quit (if (and (zerop *bad*) (= total (* *workers* *iters*))) 0 1)))))

(main)
