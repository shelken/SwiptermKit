package macimport

type Failure struct {
	Message             string
	CertificateNotFound bool
	KeychainLocked      bool
}

func (f *Failure) Error() string {
	return f.Message
}
