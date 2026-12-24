## General
- Added the changes of the 2.0b-89 to the incompatibilities
- Added the close of the connection to the notes of the 415
- Added the notes of the multi-parts, files & copies of JWTs
- Added the notes of static files, of videos & moved uploads
- Wrapping the wide lines of the notes of multi-parts & files
- Added the notes of bodies without parts & the chunk sizes
- Added the function to get the version of the loaded library
- Added the notes of the fields that a binding has to declare

## HTTP
- Comparing content types without their case & parameters
- Allowing the headers that a preflight of the admin asks for
- Finding the types of html with parameters or without them
- Answering with 415 the multi-parts of routes without them
- Using the multi-part modifier in the custom auth examples
- Documenting that the claims of a header are always tested
- Answering the preflight of admin routes without their auth
- Printing the parts of requests that arrive without any name
- Answering with 400 a multi-part without the last boundary
- Keeping a file that has the path of the one that was moved
- Taking multi-part types without their params as multi-part
- Opening the files & the videos before sending the headers
- Sending only the headers of a video to the HEAD requests
- Keeping the algorithm in the copy of a JWT without its key
- Documented the limit of the parser and of the JWT getters
- Fixing the sum of the start and the chunk of a video range
- Answering with 500 the static files that can not be opened
- Answering the HEAD requests of a video without its range
- Logging the reason why a file or a video could not be sent
- Documenting what the functions that send files can return
- Documenting when the handlers of a file can answer again
- Counting the files & the values of requests as unsigned int
- Fixing the links that doxygen could not find in the headers

## Tests
- Added the tests of each content type & header of the map
- Added the tests of the main routes with params in the path
- Added tests of upload modes, moved files & render status
- Added the tests of the admin routes with auth and workers
- Added a test of the multi-parts that come from their pools
- Testing that a copy of a JWT is not encoded without a key
- Testing the counters of the chunked bodies with no ending
- Testing the ranges of a video with an unlimited chunk size
- Testing the pipes with a timeout & a body without any part
- Added a test of the count of the files & values of a request
- Checking that every request of the sweeps gets a 200 first