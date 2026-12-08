.PHONY: all clean run

all: scanner indexer query

scanner: scanner.c
	gcc -O2 -Wall -Wextra -pthread scanner.c -o scanner

indexer: indexer.c
	gcc -O2 -Wall -Wextra indexer.c -o indexer

query: query.c
	gcc -O2 -Wall -Wextra query.c -o query

run: all
	mkdir -p test_dir/folderA test_dir/folderB
	echo "operating systems threads test" > test_dir/folderA/file1.txt
	echo "operating systems threads test" > test_dir/folderB/file1.txt
	echo "unique operating file" > test_dir/other.txt
	./scanner test_dir -t 4 | ./indexer index.txt
	./query -i index.txt operating threads

clean:
	rm -f scanner indexer query index.txt
