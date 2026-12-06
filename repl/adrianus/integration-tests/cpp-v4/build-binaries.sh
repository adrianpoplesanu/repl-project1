#!/usr/bin/env bash
echo -e "\033[0;36mbuilding binaries\033[0m" ;
cd ../../cpp-v4 ; 
make clean all ;
cd ../integration-tests/cpp-v4 ;
cp -r ../../cpp-v4/examples . ;
echo -e "\033[0;32mfinished!\033[0m"
