# Osprey build
#
#   make               build the simulated ECU (build/osprey-ecu)
#   make test          C unit tests (sanitizers on) + Python tests
#   make test-c        C unit tests only
#   make test-py       Python unit + end-to-end tests (needs the ECU binary)
#   make demo          start the virtual bus and the ECU, run the tester demo
#   make firmware      build an example v1.1.0 application image
#   make misra         cppcheck with the MISRA C:2012 addon on the portable core
#   make size-arm      footprint of the portable core on Cortex-M4 (-Os)
#   make clean

BUILD   ?= build
CC      ?= gcc
PYTHON  ?= python3
CROSS   ?= arm-none-eabi-

WARN    := -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes -Wconversion \
           -Wno-sign-conversion -Wcast-qual -Wmissing-prototypes
INC     := -Iinclude -Iecu -Iplatform/posix
SANITIZE ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer

CORE_SRC := src/isotp.c src/uds_server.c src/dtc.c src/crypto.c
APP_SRC  := ecu/ecu_app.c ecu/image.c
PLAT_SRC := platform/posix/main.c platform/posix/can_port.c
HDRS     := $(wildcard include/osprey/*.h ecu/*.h platform/posix/*.h tests/unit/*.h)

CFLAGS  ?= -std=c11 -O2 -g

.PHONY: all
all: $(BUILD)/osprey-ecu

# The portable core and the application must be warning-free under -Wconversion;
# the POSIX glue is built with the same flags minus -Wconversion (system headers).
$(BUILD)/osprey-ecu: $(CORE_SRC) $(APP_SRC) $(PLAT_SRC) $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(WARN) $(INC) -c src/isotp.c      -o $(BUILD)/isotp.o
	$(CC) $(CFLAGS) $(WARN) $(INC) -c src/uds_server.c -o $(BUILD)/uds_server.o
	$(CC) $(CFLAGS) $(WARN) $(INC) -c src/dtc.c        -o $(BUILD)/dtc.o
	$(CC) $(CFLAGS) $(WARN) $(INC) -c src/crypto.c     -o $(BUILD)/crypto.o
	$(CC) $(CFLAGS) $(WARN) $(INC) -c ecu/ecu_app.c    -o $(BUILD)/ecu_app.o
	$(CC) $(CFLAGS) $(WARN) $(INC) -c ecu/image.c      -o $(BUILD)/image.o
	$(CC) $(CFLAGS) $(filter-out -Wconversion,$(WARN)) $(INC) $(PLAT_SRC) \
	    $(BUILD)/isotp.o $(BUILD)/uds_server.o $(BUILD)/dtc.o $(BUILD)/crypto.o \
	    $(BUILD)/ecu_app.o $(BUILD)/image.o -o $@

# ---------------------------------------------------------------- tests
TEST_SRC := tests/unit/test_main.c tests/unit/test_isotp.c tests/unit/test_uds.c \
            tests/unit/test_dtc.c tests/unit/test_crypto.c tests/unit/test_ecu.c \
            tests/unit/ecu_fixture.c

$(BUILD)/unit_tests: $(CORE_SRC) $(APP_SRC) $(TEST_SRC) $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -O1 -g $(WARN) $(INC) -Itests/unit $(SANITIZE) \
	    $(CORE_SRC) $(APP_SRC) $(TEST_SRC) -o $@

.PHONY: test-c
test-c: $(BUILD)/unit_tests
	$<

.PHONY: test-py
test-py: $(BUILD)/osprey-ecu
	cd tester && OSPREY_ECU=$(abspath $(BUILD)/osprey-ecu) $(PYTHON) -m unittest discover -v -s tests -t .

.PHONY: test
test: test-c test-py

# ---------------------------------------------------------------- demo
.PHONY: demo
demo: $(BUILD)/osprey-ecu
	./scripts/demo.sh

.PHONY: firmware
firmware:
	@mkdir -p $(BUILD)
	cd tester && $(PYTHON) -m osprey_tester.image build --version 1.1.0 \
	    --size 24576 -o $(abspath $(BUILD)/firmware_v1.1.0.bin)

# ---------------------------------------------------------------- quality
.PHONY: misra
misra:
	cppcheck --addon=misra --enable=style --error-exitcode=1 --inline-suppr -q \
	    --suppressions-list=misra_suppressions.txt -Iinclude $(CORE_SRC)

.PHONY: cppcheck
cppcheck:
	cppcheck --enable=warning,style,performance,portability --error-exitcode=1 \
	    --inline-suppr -q --suppress=missingIncludeSystem --suppress=variableScope \
	    -Iinclude -Iecu $(CORE_SRC) $(APP_SRC)

ARM_FLAGS := -mcpu=cortex-m4 -mthumb -Os -std=c11 -ffunction-sections -fdata-sections \
             -ffreestanding $(WARN) -Iinclude -DISOTP_MAX_PAYLOAD=1024u

.PHONY: size-arm
size-arm:
	@mkdir -p $(BUILD)/arm
	@for f in $(CORE_SRC); do \
	    $(CROSS)gcc $(ARM_FLAGS) -c $$f -o $(BUILD)/arm/$$(basename $$f .c).o || exit 1; \
	done
	$(CROSS)size -t $(BUILD)/arm/*.o

.PHONY: clean
clean:
	rm -rf $(BUILD) tester/**/__pycache__ *.nvm *.nvm.tmp
