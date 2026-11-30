# Origin: macuda cuda-shim/Makefile @ 4dfe821 (its shim rules only).
SB := $(B)/shim
SHIM_ARCH ?= sm_120
CUDA_INC ?= build/cuda/cuda-13/include
ifeq ($(origin ICUDA_LLVM_PREFIX),undefined)
ICUDA_LLVM_PREFIX := $(shell brew --prefix llvm 2>/dev/null)
endif
SHIM_LLVM := $(ICUDA_LLVM_PREFIX)
SHIM_DEMANGLE := $(SHIM_LLVM)/lib/libLLVMDemangle.a
CXX ?= c++
SHIM_INC := -Ishim/cudart -Ilibicuda/include -isystem $(CUDA_INC)
SHIM_CFLAGS = $(CFLAGS) -ffile-prefix-map=$(CURDIR)/= $(SHIM_INC)
SHIM_H := $(wildcard shim/cudart/*.h) libicuda/include/tinynv.h


$(SB)/.inputs: | $(B)
	@mkdir -p $(SB)
	@[ -n "$(CUDA_INC)" ] && [ -f "$(CUDA_INC)/cuda_runtime_api.h" ] || { echo "shim: no CUDA 13 headers (CUDA_INC='$(CUDA_INC)'): run bash toolchain/setup.sh, or set CUDA_INC" >&2; exit 1; }
	@[ -f "$(SHIM_DEMANGLE)" ] && [ -f "$(SHIM_LLVM)/include/llvm/Demangle/Demangle.h" ] || { echo "shim: no LLVM demangler under ICUDA_LLVM_PREFIX='$(SHIM_LLVM)' (brew install llvm, or set ICUDA_LLVM_PREFIX)" >&2; exit 1; }
	@touch $@


SHIM_CUBIN_DIR ?= build/cuda/shim-cubins
SHIM_CUBIN_ARCHES := $(if $(filter multi,$(SHIM_ARCH)),sm_86 sm_120,$(SHIM_ARCH))
SHIM_CUBINS := $(foreach a,sm_86 sm_120,$(addsuffix .$(a).cubin,shim/kernels/copy1d shim/kernels/copy2d shim/kernels/keepalive shim/cublas/gemm))
.PHONY: verify-shim-cubins
verify-shim-cubins:
	@for path in $(SHIM_CUBINS); do \
	  if [ ! -f "$(SHIM_CUBIN_DIR)/$$path" ] && [ ! -L "$(SHIM_CUBIN_DIR)/$$path" ]; then \
	    echo "shim: missing $$path under $(SHIM_CUBIN_DIR); run bash toolchain/setup.sh or set SHIM_CUBIN_DIR" >&2; exit 1; \
	  fi; done
	@bash toolchain/verify-cubins.sh --arch all --root "$(SHIM_CUBIN_DIR)"
$(SB)/cubins.arch: FORCE | verify-shim-cubins
	@mkdir -p $(@D)
	@echo '$(SHIM_ARCH)' | cmp -s - $@ || echo '$(SHIM_ARCH)' > $@

$(SB)/cubin/%.cubin: $(SB)/cubins.arch toolchain/cubins.manifest
	@mkdir -p $(@D)
	cat $(foreach a,$(SHIM_CUBIN_ARCHES),"$(SHIM_CUBIN_DIR)/shim/$(if $(filter gemm,$*),cublas,kernels)/$*.$(a).cubin") > $@.tmp && mv $@.tmp $@
$(SB)/cubin/icudart_%.c: $(SB)/cubin/%.cubin
	cd $(SB)/cubin && xxd -i -n icudart_cubin_$* $*.cubin > icudart_$*.c
$(SB)/cubin/icublas_gemm.c: $(SB)/cubin/gemm.cubin
	cd $(SB)/cubin && xxd -i -n icublas_cubin_gemm gemm.cubin > icublas_gemm.c

.SECONDARY: $(foreach n,copy1d copy2d keepalive gemm,$(SB)/cubin/$(n).cubin) $(addprefix $(SB)/cubin/,icudart_copy1d.c icudart_copy2d.c icudart_keepalive.c icublas_gemm.c)
$(SB)/cubin/%.o: $(SB)/cubin/%.c
	$(CC) $(CFLAGS) -fvisibility=hidden -c $< -o $@


SHIM_RT_OBJ := $(addprefix $(SB)/obj/cudart/,cudart.o cudart_api.o graph.o fatbin.o hostpool.o demangle.o) \
               $(addprefix $(SB)/cubin/,icudart_copy1d.o icudart_copy2d.o icudart_keepalive.o)
SHIM_BL_OBJ := $(SB)/obj/cublas/cublas.o $(SB)/cubin/icublas_gemm.o
$(SB)/obj/%.o: shim/%.c $(SHIM_H) | $(SB)/.inputs
	@mkdir -p $(@D)
	$(CC) $(SHIM_CFLAGS) -c $< -o $@
$(SB)/obj/cudart/demangle.o: shim/cudart/demangle.cpp | $(SB)/.inputs
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Werror -ffile-prefix-map=$(CURDIR)/= -isystem $(SHIM_LLVM)/include -c $< -o $@
$(B)/libicudart.a: $(SHIM_RT_OBJ)
	ar rcs $@.tmp $^ && mv $@.tmp $@
$(B)/libicublas.a: $(SHIM_BL_OBJ)
	ar rcs $@.tmp $^ && mv $@.tmp $@
SHIM_LIBS := $(B)/libicublas.a $(B)/libicudart.a
SHIM_LINK = $(SHIM_DEMANGLE) -lc++ -lpthread


SHIM_T := shim/test
SHIM_TFLAGS = $(SHIM_CFLAGS) -I$(SHIM_T)
$(SB)/mock_tinynv.o: $(SHIM_T)/mock_tinynv.c $(SHIM_T)/mock_tinynv.h libicuda/include/tinynv.h | $(SB)/.inputs
	$(CC) $(SHIM_TFLAGS) -c $< -o $@
$(SB)/findings $(SB)/threads $(SB)/fuzz_e $(SB)/events $(SB)/symbols $(SB)/kernel_names $(SB)/sample_apis: $(SB)/%: $(SHIM_T)/%.c $(SB)/mock_tinynv.o $(SHIM_LIBS) $(SHIM_T)/mock_tinynv.h $(SHIM_T)/harness.h $(SHIM_T)/fixture.h
	$(CC) $(SHIM_TFLAGS) -o $@ $< $(SB)/mock_tinynv.o $(SHIM_LIBS) $(SHIM_LINK)

$(SB)/error_names.inc: $(CUDA_INC)/driver_types.h | $(SB)/.inputs
	awk '/^enum __device_builtin__ cudaError$$/,/^};/' $< | sed -n 's/^[ ,]*\(cuda[A-Za-z0-9]*\) *= *\([0-9][0-9]*\).*/E(\1, \2)/p' > $@.tmp
	@[ -s $@.tmp ] || { echo "shim: no cudaError enumerators read from $<" >&2; rm -f $@.tmp; exit 1; }
	mv $@.tmp $@
$(SB)/error_names: $(SHIM_T)/error_names.c $(SB)/error_names.inc $(SB)/mock_tinynv.o $(SHIM_LIBS) $(SHIM_T)/harness.h
	$(CC) $(SHIM_TFLAGS) -I$(SB) -o $@ $< $(SB)/mock_tinynv.o $(SHIM_LIBS) $(SHIM_LINK)

# macuda's shim tests, ported
SHIM_NULL_TESTS := link_smoke cublas_contract splitk_dispatch batched_capture test_pick_image fresh_alloc
$(addprefix $(SB)/,$(SHIM_NULL_TESTS)): $(SB)/%: $(SHIM_T)/%.c $(SHIM_LIBS) $(B)/libicuda.a
	$(CC) $(SHIM_TFLAGS) -o $@ $< $(SHIM_LIBS) $(B)/libicuda.a $(SHIM_LINK)
shim: $(B)/libicudart.a $(B)/libicublas.a $(addprefix $(SB)/,findings threads fuzz_e error_names events symbols kernel_names sample_apis $(SHIM_NULL_TESTS))


SHIM_RUN := env -u TINYNV_SOCKET -u TINYNV_PCI
test-shim: shim
	CUDA_INC="$(abspath $(CUDA_INC))" bash $(SHIM_T)/makefile-guard.sh
	$(MAKE) --no-print-directory test-shim-run
	$(MAKE) --no-print-directory test-shim-tsan

test-shim-run: verify-shim-cubins
	$(SHIM_RUN) $(SB)/findings
	$(SHIM_RUN) $(SB)/threads
	$(SHIM_RUN) $(SB)/error_names
	$(SHIM_RUN) $(SB)/events
	$(SHIM_RUN) $(SB)/symbols
	$(SHIM_RUN) $(SB)/kernel_names
	$(SHIM_RUN) $(SB)/sample_apis
	$(SHIM_RUN) ICUDA_NULL_DEVICE=1 $(SB)/link_smoke
	$(SHIM_RUN) ICUDA_NULL_DEVICE=1 $(SB)/cublas_contract
	$(SHIM_RUN) ICUDA_NULL_DEVICE=1 $(SB)/fresh_alloc reuse 1
	$(SHIM_RUN) ICUDA_NULL_DEVICE=1 $(SB)/fresh_alloc reuse 256
	$(SHIM_RUN) $(SB)/test_pick_image "$(SHIM_CUBIN_DIR)/shim/kernels"
	$(SHIM_RUN) ICUDA_NULL_DEVICE=1 sh $(SHIM_T)/splitk_check.sh $(SB)/splitk_dispatch
	$(SHIM_RUN) ICUDA_NULL_DEVICE=1 sh $(SHIM_T)/batched_capture_check.sh $(SB)/batched_capture
	bash shim/tools/coverage.sh --check $(B)


test-shim-tsan:
	$(MAKE) --no-print-directory B=$(B)/tsan CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=thread" $(B)/tsan/shim/threads
	$(SHIM_RUN) TSAN_OPTIONS=halt_on_error=1 $(B)/tsan/shim/threads


fuzz-e:
	$(MAKE) --no-print-directory B=build-asan CFLAGS="-O1 -g -Wall -Wextra -Werror -std=c11 -D_DARWIN_C_SOURCE -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer" build-asan/shim/fuzz_e
	$(SHIM_RUN) ASAN_OPTIONS=abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 build-asan/shim/fuzz_e $(FUZZ_E_ITERS)


analyze-shim: | $(SB)/.inputs
	@out=$$(for f in shim/cudart/*.c shim/cublas/*.c shim/test/mock_tinynv.c; do clang --analyze -std=c11 -D_DARWIN_C_SOURCE $(SHIM_INC) -Ishim/test \
	  -Xanalyzer -analyzer-output=text -o /dev/null $$f 2>&1; done); \
	if [ -n "$$out" ]; then echo "$$out"; exit 1; fi; echo "analyze: clang --analyze reports nothing for:" shim/cudart/*.c shim/cublas/*.c shim/test/mock_tinynv.c


SO := $(SB)/old-$(MACUDA_SHORT)
SO_SRC := $(MACUDA_BASELINE)/cuda-shim
SO_FLAGS := -std=c11 -g -O1 -D_DARWIN_C_SOURCE -w -fsanitize=address,undefined -fno-omit-frame-pointer \
            -I$(SO_SRC)/include -I$(SO_SRC)/libtinycudart -isystem $(CUDA_INC)
SO_OBJ := $(addprefix $(SO)/,cudart.o cudart_api.o graph.o fatbin.o hostpool.o cublas.o demangle.o copy1d_cubin.o copy2d_cubin.o keepalive_cubin.o gemm_cubin.o)
$(SO)/%.o: $(SO_SRC)/libtinycudart/%.c $(MACUDA_STAMP) | $(SB)/.inputs
	@mkdir -p $(@D)
	$(CC) $(SO_FLAGS) -c $< -o $@
$(SO)/cublas.o: $(SO_SRC)/libtinycublas/cublas.c $(MACUDA_STAMP) | $(SB)/.inputs
	@mkdir -p $(@D)
	$(CC) $(SO_FLAGS) -c $< -o $@
$(SO)/demangle.o: $(SO_SRC)/libtinycudart/demangle.cpp $(MACUDA_STAMP) | $(SB)/.inputs
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O1 -w -isystem $(SHIM_LLVM)/include -c $< -o $@
$(SO)/%_cubin.o: $(SB)/cubin/%.cubin
	@mkdir -p $(@D)
	cd $(SB)/cubin && xxd -i -n $*_cubin $*.cubin > $(abspath $(SO))/$*_cubin.c
	$(CC) -c -w $(SO)/$*_cubin.c -o $@
$(SO)/mock_tinynv.o: $(SHIM_T)/mock_tinynv.c $(SHIM_T)/mock_tinynv.h | $(SB)/.inputs
	@mkdir -p $(@D)
	$(CC) $(SO_FLAGS) -Ilibicuda/include -I$(SHIM_T) -c $< -o $@
$(SO)/findings: $(SHIM_T)/findings.c $(SHIM_T)/harness.h $(SHIM_T)/fixture.h $(SO_OBJ) $(SO)/mock_tinynv.o
	$(CC) $(SO_FLAGS) -Ilibicuda/include -I$(SHIM_T) -DSHIM_OLD -o $@ $< $(SO_OBJ) $(SO)/mock_tinynv.o $(SHIM_LINK)
test-shim-red: $(MACUDA_STAMP)
	+$(MAKE) --no-print-directory $(SO)/findings $(SB)/findings
	@cat $(MACUDA_STAMP)
	$(SHIM_RUN) ASAN_OPTIONS=detect_leaks=0:abort_on_error=0 UBSAN_OPTIONS=halt_on_error=1 $(SO)/findings --old

.PHONY: shim test-shim test-shim-run test-shim-tsan fuzz-e analyze-shim test-shim-red
