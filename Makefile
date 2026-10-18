# PenguinBlox — thin wrapper around ./pbx
.PHONY: all fetch extract patch build compat check run probe inspect status clean

all:
	./pbx all

fetch:
	./pbx fetch

extract:
	./pbx extract

patch:
	./pbx patch

build:
	./pbx build

compat:
	./pbx compat

check:
	./pbx check

run:
	./pbx run

probe:
	./pbx probe

inspect:
	./pbx inspect

status:
	./pbx status

clean:
	./pbx clean
