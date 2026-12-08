CC = gcc
CFLAGS = -O2 -Wall -Wextra
DIR ?= test_dir
THREADS ?= 4
INDEX ?= index.txt

.PHONY: all clean run

all: scanner indexer query

scanner: scanner.c
	$(CC)$(CFLAGS) -pthread scanner.c -o scanner

indexer: indexer.c
	$(CC)$(CFLAGS) indexer.c -o indexer

query: query.c
	$(CC)$(CFLAGS) query.c -o query

run: all
	@if [ ! -d "$(DIR)" ]; then \
		mkdir -p $(DIR)/folderA$(DIR)/folderB; \
		echo "operating systems threads test" > $(DIR)/folderA/file1.txt; \
		echo "operating systems threads test" > $(DIR)/folderB/file1.txt; \
		echo "unique operating file" > $(DIR)/other.txt; \
	fi
	./scanner $(DIR) -t $(THREADS) \vert{} ./indexer$(INDEX)
	./query -i $(INDEX) operating threads

clean:
	rm -f scanner indexer query $(INDEX)