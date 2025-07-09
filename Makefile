#
# PSL Custom programs.
#

# .deb settings
PKG=psl-progs
VERS=1.0.1
ARCH=$(shell dpkg-architecture -q DEB_BUILD_ARCH)
DEBPKG=../${PKG}_${VERS}_${ARCH}.deb

#
# TARGDIRS: Directories to recursively submake.
#
# Each must have a Makefile that creates at least an executable
# with the same name as the directory.
#
# Each must also have an "install" target that copies the executables
# and config files etc to a root filesystem $(FS).  This will all
# become part of the eventual .deb file.
#
# The script ./build-deb should be updated to do any needed
# install/uninstall actions (e.g. systemctl enable/disable stuff).
# Look for postinst and prerm and add code there.
#
TARGDIRS=watchdog
.PHONY: $(TARGDIRS)
TARGS=$(foreach dir,$(TARGDIRS),$(dir)/$(dir))

#
# All the executables, files, and finally the .deb containing them
#
all: $(TARGS) $(DEBPKG)

#
# Rootfs-like directory where submakes should install their files
#
FS=fs

# Target used by package.toml
$(PKG): $(DEBPKG)

$(TARGS):
	@echo Building in $(dir $@)
	make -C $(dir $@)

# Function to submake any target, destination $(FS)
TARGMF=FS=$(PWD)/$(FS)
define RUNTARG
    for i in $(foreach dir,$(TARGDIRS),$(dir));\
    do make -C $$i $(TARGMF) $@;\
    done
endef

# Clean everything
clean:
	$(call RUNTARG)
	rm -rf $(DEBPKG) $(FS)

# Install rule for each target into the $(FS)
install: $(TARGS)
	$(call RUNTARG)

# Create the .deb
$(DEBPKG): install 
	./build-deb $(PKG) $(VERS) $(ARCH) $(FS)
