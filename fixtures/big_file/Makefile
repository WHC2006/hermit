.PHONY: check

check:
	@test -f lines.txt || { echo "lines.txt missing"; exit 1; }
	@seq -f 'line %04g' 1 500 | cmp - lines.txt && echo "check: PASSED ($$(wc -c < lines.txt) bytes)"
