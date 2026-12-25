.PHONY: build test verify preflight install clean

TEST_CC := TMPDIR="$(CURDIR)/build/tmp" xcrun --sdk macosx clang
TEST_FLAGS := -Wall -Wextra -Werror -IShared/include
SANITIZE := -fsanitize=address,undefined -fno-sanitize-recover=all
CLIENT_TEST := $(TEST_CC) -std=c11 $(TEST_FLAGS) -IClientSDK/C/include Tests/ClientQueueTests.c
CLIENT_LIBS := -framework IOKit -framework CoreFoundation

build:
	./scripts/build_bundle.sh

test:
	mkdir -p build/tmp
	$(TEST_CC)++ -std=c++20 $(TEST_FLAGS) $(SANITIZE) Shared/src/USBDriverValidation.cpp \
		Tests/ProtocolAndValidationTests.cpp -o build/ProtocolAndValidationTests
	./build/ProtocolAndValidationTests
	$(CLIENT_TEST) $(SANITIZE) $(CLIENT_LIBS) -o build/ClientQueueTests
	./build/ClientQueueTests
	$(CLIENT_TEST) -DSWIFT_SESSION_TEST -c -o build/SessionTransport.o
	TMPDIR="$(CURDIR)/build/tmp" xcrun --sdk macosx swiftc -swift-version 6 -warnings-as-errors \
		-module-cache-path build/ModuleCache -import-objc-header ClientSDK/C/include/USBDriverClient.h \
		-I Shared/include ClientSDK/Swift/USBDriverClientSwift.swift Tests/StreamSessionTests.swift \
		build/SessionTransport.o $(CLIENT_LIBS) -o build/StreamSessionTests
	./build/StreamSessionTests
	./Tests/test_provisioning_validation.sh
	./Tests/test_bundle_verifier.sh
	./Tests/hardware_acceptance_suite.sh --self-test

verify:
	./Tests/verify_bundle_and_env.sh $(if $(filter developer-id,$(SIGNING_MODE)),--signing-mode developer-id)

preflight:
	@test -f Tests/hardware_acceptance_suite.sh || { echo "Stage 05 hardware acceptance suite is missing." >&2; exit 1; }
	./Tests/hardware_acceptance_suite.sh --preflight

install:
	./scripts/install_bundle.sh build/USBDriverHost.app /Applications

clean:
	rm -rf build
