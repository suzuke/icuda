SDK := /Applications/Xcode.app/Contents/Developer/Platforms/DriverKit.platform/Developer/SDKs/DriverKit24.5.sdk
OUT ?= ../build/dext
TARGET := -target arm64-apple-driverkit24.0 -isysroot $(SDK)
CXXFLAGS := $(TARGET) -std=gnu++20 -Wall -Wextra -Werror
IIGFLAGS := --deployment-target 24.0 -- -isysroot $(SDK) -x c++ -std=gnu++20 -D__IIG=1 -I$(SDK)/System/DriverKit/System/Library/Frameworks/DriverKit.framework/Headers
.PHONY: all test mutants
all: $(OUT)/ICudaD0.dext/ICudaD0 $(OUT)/probe
$(OUT):
	mkdir -p $@
$(OUT)/ICudaDriver.stamp: ICudaDriver.iig | $(OUT)
	xcrun --sdk driverkit iig --def $< --header $(OUT)/ICudaDriver.h --impl $(OUT)/ICudaDriver.iig.cpp $(IIGFLAGS)
	touch $@
$(OUT)/ICudaClient.stamp: ICudaClient.iig | $(OUT)
	xcrun --sdk driverkit iig --def $< --header $(OUT)/ICudaClient.h --impl $(OUT)/ICudaClient.iig.cpp $(IIGFLAGS)
	touch $@
$(OUT)/ICudaDriver.o: ICudaDriver.cpp adapter.h core.h $(OUT)/ICudaDriver.stamp
	xcrun clang++ $(CXXFLAGS) -I$(OUT) -c $< -o $@
$(OUT)/ICudaClient.o: ICudaClient.cpp adapter.h $(OUT)/ICudaClient.stamp $(OUT)/ICudaDriver.stamp
	xcrun clang++ $(CXXFLAGS) -I$(OUT) -c $< -o $@
$(OUT)/%.iig.o: $(OUT)/%.stamp
	xcrun clang++ $(CXXFLAGS) -c $(OUT)/$*.iig.cpp -o $@
$(OUT)/core.o: core.c core.h | $(OUT)
	xcrun clang $(TARGET) -std=c11 -Wall -Wextra -Werror -c $< -o $@
$(OUT)/ICudaD0.dext/ICudaD0: $(OUT)/ICudaDriver.o $(OUT)/ICudaClient.o $(OUT)/ICudaDriver.iig.o $(OUT)/ICudaClient.iig.o $(OUT)/core.o Info.plist ICudaD0.entitlements
	mkdir -p $(OUT)/ICudaD0.dext
	xcrun clang++ $(TARGET) $(filter %.o,$^) -framework DriverKit -framework PCIDriverKit -o $@
	cp Info.plist $(OUT)/ICudaD0.dext/Info.plist
$(OUT)/probe: probe.c | $(OUT)
	xcrun clang -std=c11 -Wall -Wextra -Werror $< -framework IOKit -framework CoreFoundation -o $@
$(OUT)/core-test: core.c core.h core-test.c | $(OUT)
	clang -std=c11 -Wall -Wextra -Werror core.c core-test.c -o $@
test: $(OUT)/core-test
	$(OUT)/core-test
	$(MAKE) --no-print-directory mutants
mutants:
	python3 mutants.py
