set -e
# "plugin -i slang" of scripts for the separate plugin also works if read_slang is built in
if ! ${YOSYS} -QT -H | grep -q "^ *read_slang "; then
	echo "read_slang is not built in"
	exit 0
fi
rm -rf plugin_built_in
mkdir plugin_built_in
cd plugin_built_in
echo "module top (input a, output y); assign y = a; endmodule" > top.sv
${YOSYS} -p "plugin -i slang; read_slang top.sv; select -assert-count 1 top/w:y" | grep -q "Plugin .slang' is built into this Yosys"
${YOSYS} -m slang.so -p "read_slang top.sv"

# other plugins, and a file that is no plugin, are still an error
if ${YOSYS} -p "plugin -i not_there"; then exit 1; fi
if ${YOSYS} -p "plugin -i ./slang.so"; then exit 1; fi
echo "not a plugin" > slang.so
if ${YOSYS} -p "plugin -i slang.so"; then exit 1; fi
if YOSYS_PLUGIN_PATH=$PWD ${YOSYS} -p "plugin -i slang"; then exit 1; fi
cd ..
rm -rf plugin_built_in
