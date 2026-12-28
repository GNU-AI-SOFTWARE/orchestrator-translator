;;;; unit-tests.lisp — Common Lisp unit tests for the /orchestrate translator.
;;;; SPDX-License-Identifier: GPL-3.0-or-later
;;;;
;;;; Drives the translator binary one command per process (stdio transport,
;;;; dir: instances, mem storage) and asserts: exactly ONE response line
;;;; containing the expected substring.  Run with:
;;;;   sbcl --script unit-tests.lisp [path-to-binary]

(require :asdf)

(defparameter *binary*
  (or (second sb-ext:*posix-argv*)
      (namestring (merge-pathnames "../../src/orchestrator-translator" (make-pathname :name nil :type nil :defaults *load-truename*)))))

(defparameter *work* (uiop:temporary-directory))
(defparameter *failures* 0)
(defparameter *tests* 0)

(defun ensure-llm-stub ()
  "Create the fake llm1.out the binary expects in the dir: transport."
  (ensure-directories-exist (merge-pathnames "llm1.in" *work*))
  (with-open-file (s (merge-pathnames "llm1.out" *work*)
                     :direction :output :if-exists :supersede)
    (format s "Output:~%[0]: 0.9~%")))

(defun run-cmd (line)
  "Run one command line through the binary; return the response string."
  (ensure-llm-stub)
  (with-output-to-string (out)
    (uiop:run-program
     (list *binary* "--instances" (format nil "dir:~a" (namestring *work*))
           "--storage" "mem")
     :input (make-string-input-stream (concatenate 'string line (string #\newline)))
     :output out :error-output (make-broadcast-stream))))

(defun check (line expected-substring &key (single-line-p t))
  "One unit test: LINE must produce a response containing EXPECTED.
   By default the response must be a SINGLE line (single-line-p nil for
   multi-line answers such as (metrics))."
  (incf *tests*)
  (let* ((output (string-right-trim (string #\newline) (run-cmd line)))
         (newlines (count #\newline output)))
    (unless (and (or (not single-line-p) (= 0 newlines))
                 (search expected-substring output :test #'string=))
      (incf *failures*)
      (format t "FAIL: ~s~%  expected: ~s~%  got: ~a~%" line expected-substring output))))

(defun main ()
  (format t "unit-tests.lisp — binary: ~a~%" *binary*)
  ;; --- protocol basics ---
  (check "(status)" "\"run_id\":")
  (check "(result)" "\"empty\": true")
  (check "(history)" "\"run_id\"")
  (check "(metrics)" "gnuai_fleet_online" :single-line-p nil)
  (check "(agents)" "\"count\": 72")
  (check "(spec \"lisp\")" "\"spec\": \"common-lisp\"")
  ;; --- Common Lisp reader forms ---
  (check "(spec :name \"common-lisp\")" "\"spec\": \"common-lisp\"")
  (check "#| bloc |# (status)" "\"run_id\":")
  (check "#| a #| b |# c |# (status)" "\"run_id\":")
  (check "'(status)" "\"run_id\":")
  (check "(run #:instances #x2 #:topologies (\"2,4,1\") #:input (#b1010 #o17 2d1 1/3) #:aggregate mean)" "\"run_id\":")
  (check "(run :instances 1 :topologies (\"2,4,1\") :input (0.5) :aggregate :mean)" "\"run_id\":")
  (check "(autolearn #:enabled #t #:threshold 0.9)" "\"autolearn\"")
  ;; --- hostile inputs: clean single-line {\"invalid\": ...}, never a crash ---
  (check "(bogus)" "{\"invalid\":")
  (check "(run #:instances 999 #:topologies (\"2,4,1\") #:input (0.5) #:aggregate mean)" "\"invalid\": \"instances\"")
  (check "(run #:instances 1 #:topologies (\"2,4,1\") #:input (`; rm -rf /) #:aggregate mean)" "\"invalid\":")
  (check "(spec \"lisp\\\" OR 1=1 --\")" "\"invalid\":")
  (check "(fetch \"file:///etc/passwd\")" "\"invalid\":")
  (check (format nil "(agent #:goal \"~a\" #:tools (status) #:max-turns 8)"
                 (make-string 60000 :initial-element #\x))
        "{\"invalid\":")
  (check (concatenate 'string (make-string 60000 :initial-element #\') "(status)") "{\"invalid\":")
  ;; --- summary ---
  (format t "~&unit-tests: ~d tests, ~d failures~%" *tests* *failures*)
  (uiop:quit (if (zerop *failures*) 0 1)))

(main)
