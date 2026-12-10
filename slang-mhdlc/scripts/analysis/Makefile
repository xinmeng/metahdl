# Bottom-up module analysis driven by the complete module dependency graph.
#
#   make -j8    analyze every module; at most 8 run at once and a module
#               starts only after all modules it instantiates have finished
#   make -j     no explicit bound (ready set is still limited by the DAG)
#   make clean  drop stamps and the result database
#
# WORKDIR points at the data workspace that holds out/module_dep_records.csv
# and the RTL filelist. The default preserves the original layout where this
# Makefile lives in <workdir>/analysis. When running from this repository:
#
#   make -j8 WORKDIR=/path/to/work
#
# deps.mk is generated from $(WORKDIR)/out/module_dep_records.csv and defines
# MODULES plus one prerequisite line per upper module.

PYTHON   ?= python3
WORKDIR  ?= ..
DEPS_CSV := $(WORKDIR)/out/module_dep_records.csv
FILELIST := $(WORKDIR)/DWC_pcie_ctl.local.f
DB       := analysis.db

-include deps.mk

STAMPS := $(addprefix .stamps/,$(addsuffix .done,$(MODULES)))

.DELETE_ON_ERROR:
.DEFAULT_GOAL := all

.PHONY: all clean

all: $(STAMPS)

# Remade automatically when the dependency graph or filelist changes; make
# restarts after. Per-module RTL prerequisites are emitted into deps.mk.
deps.mk: gen_deps_mk.py $(DEPS_CSV) $(FILELIST)
	$(PYTHON) gen_deps_mk.py --deps $(DEPS_CSV) --filelist $(FILELIST) --out $@

$(DB): schema.sql analyze_module.py $(DEPS_CSV)
	$(PYTHON) analyze_module.py --init-db --db $@ --deps $(DEPS_CSV)

.stamps:
	mkdir -p $@

# Normal prerequisites make a dependency/script/schema change re-run all
# analyses; the database is order-only so per-module writes do not.
.stamps/%.done: analyze_module.py schema.sql $(DEPS_CSV) | .stamps $(DB)
	$(PYTHON) analyze_module.py --db $(DB) --module $*
	@touch $@

clean:
	rm -rf .stamps deps.mk $(DB) $(DB)-wal $(DB)-shm