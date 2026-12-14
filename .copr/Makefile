# COPR "make_srpm" method: builds the source RPM from a checkout of the tag.
# COPR sets outdir and spec; Source0 is fetched from the GitHub tag archive.
spec ?= packaging/rpm/pvai.spec
outdir ?= .

srpm:
	dnf -y install rpmdevtools rpm-build
	spectool -g -C $(outdir) $(spec)
	rpmbuild -bs --define "_sourcedir $(outdir)" --define "_srcrpmdir $(outdir)" $(spec)
